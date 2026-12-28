// ============================================================================
// 文件：uploadtask.cpp
// 作用：UploadTask 的实现（事件驱动状态机，全部在主线程异步执行）：
//   start() → computeHash() → Probing → GET /upload/status
//     → handleStatus() 解析区间、算缺失缺口
//     → Uploading → uploadNextChunk() 逐片 POST /upload
//       → handleChunk()：失败重试（可暂停/取消打断）、成功累加 done 并推下一片
//       → 最后一片收到 "上传完成" → finishSuccess()
//   暂停 abort 在途请求保留服务端已完成片；继续重新查 status；取消额外 POST /upload/abort。
// ============================================================================
#include "uploadtask.h"

#include <QFileInfo>
#include <QCryptographicHash>
#include <QNetworkRequest>
#include <QUrl>
#include <QDebug>
#include <algorithm>

static QString enc(const QString &s) { return QString::fromLatin1(QUrl::toPercentEncoding(s)); }
static const quint64 kFnvOffset = 1469598103934665603ULL; // 与 server client/upload_client.cpp 完全一致
static const quint64 kFnvPrime = 1099511628211ULL;

// 构造函数：
//   - m_tick 每 200ms 触发一次 onTick() 计算并上报进度/速度；
//   - m_retryTimer 单次定时器：分片失败退避到点后，如果仍处于 Uploading 且没有在途请求，
//     重新调用 uploadNextChunk() 发同一片。
UploadTask::UploadTask(QObject *parent) : QObject(parent)
{
    m_tick.setInterval(200); // 进度/速度刷新周期：200ms
    connect(&m_tick, &QTimer::timeout, this, &UploadTask::onTick);
    m_retryTimer.setSingleShot(true); // 分片失败后的单次退避重试
    connect(&m_retryTimer, &QTimer::timeout, this, [this]() {
        if (m_state == Uploading && !m_reply)
            uploadNextChunk();
    });
}

// 析构：停止所有定时器；若有在途请求先 abort；关闭本地文件。
// 注意：不调用 /upload/abort，服务端已收到的分片保留，下次选同一文件还能续传。
UploadTask::~UploadTask()
{
    m_tick.stop();
    m_retryTimer.stop();
    abortReply();
    if (m_file.isOpen())
        m_file.close();
}

// 把底层错误翻译成用户能直接照做的中文提示：
//   - ConnectionRefused → 服务端没启动或端口错；HostNotFound → 地址拼写错；
//     Timeout/RemoteHostClosed → 网络/服务中断；
//   - HTTP 401/403/404 附排查建议（是否连到别的服务/端口）；
//   - 有响应正文（例如服务端 "ERR 分片参数非法"）时原样带上，方便对照服务端日志。
QString UploadTask::friendlyError(int status, QNetworkReply::NetworkError err, const QString &errStr, const QString &body)
{
    if (err != QNetworkReply::NoError)
    {
        if (err == QNetworkReply::ConnectionRefusedError)
            return "无法连接服务器（Connection refused）：请确认服务端已启动，且地址与端口填写正确";
        if (err == QNetworkReply::HostNotFoundError)
            return "找不到服务器主机（Host not found）：请检查服务器地址拼写";
        if (err == QNetworkReply::TimeoutError)
            return "连接服务器超时：请检查网络或服务端是否卡住";
        if (err == QNetworkReply::RemoteHostClosedError)
            return "服务器提前关闭了连接（可能服务端已停止或请求被拒绝）";
        if (err == QNetworkReply::ProtocolFailure)
            return "协议错误：地址可能不是本服务的上传接口";
        return errStr.isEmpty() ? "网络错误" : errStr;
    }
    QString hint;
    if (status == 401 || status == 403)
        hint = "（服务端拒绝访问，检查是否连到了别的网站/端口）";
    else if (status == 404)
        hint = "（接口不存在：检查服务器地址端口是否正确、是否为本项目服务端）";
    if (!body.isEmpty())
        return QString("HTTP %1%s：%2").arg(status).arg(hint, body);
    return QString("HTTP %1%2").arg(status).arg(hint);
}

// 中止当前在途请求：先置空成员并断开信号，再 abort+deleteLater，避免回调重入。
void UploadTask::abortReply()
{
    if (!m_reply)
        return;
    QNetworkReply *r = m_reply;
    m_reply = nullptr;
    r->disconnect(this);
    r->abort();
    r->deleteLater();
}

// 取消/失败共用收尾：停定时器、中止请求、关文件、清运行缓存并回 Idle（不动服务端断点）。
void UploadTask::clearRunState()
{
    m_tick.stop();
    m_retryTimer.stop();
    abortReply();
    if (m_file.isOpen())
        m_file.close();
    m_missing.clear();
    m_chunkData.clear();
    m_inflightSent = 0;
    m_state = Idle;
}

// 跳过已覆盖的缺口并把 m_pos 对齐到下一缺口起点；返回是否还有缺口可传。
bool UploadTask::advanceGap()
{
    while (m_gapIndex < m_missing.size() && m_pos > m_missing[m_gapIndex].end)
    {
        ++m_gapIndex;
        if (m_gapIndex < m_missing.size())
            m_pos = m_missing[m_gapIndex].start;
    }
    return m_gapIndex < m_missing.size();
}

// 一次性的临时状态全部归零：
//   停定时器、置空并 abort/deleteLater 在途请求（先 disconnect 防回调重入）、
//   关闭旧文件、清空分片数据/区间队列/缺口/进度/重试计数/上次响应。
// 不清理 m_baseUrl 等由 start() 重新赋值；不碰服务端任何东西。
void UploadTask::resetTransient()
{
    m_tick.stop();
    m_retryTimer.stop();
    abortReply();
    if (m_file.isOpen())
        m_file.close();
    m_reqKind = NoRequest;
    m_chunkData.clear();
    m_missing.clear();
    m_chunkStart = 0;
    m_chunkLen = 0;
    m_inflightSent = 0;
    m_gapIndex = 0;
    m_pos = 0;
    m_attempt = 0;
    m_done = 0;
    m_md5.clear();
    m_speed.reset(0);
    m_lastResponse.clear();
}

// 计算 16 位十六进制文件标识，算法和参考客户端 upload_client.cpp 完全一致：
//   h = FNV-1a 64 初始值 1469598103934665603，素数 1099511628211，无符号 64 位自然溢出；
//   依次混入：文件名 UTF-8 字节、字符串 "-大小-"、以及 3 个抽样点各最多 1MB：
//     点1 = 0，点2 = size/2 - 512KB（size>1MB 时，否则 0），点3 = size - 1MB（否则 0）；
//   小文件(<=1MB)三个点都是 0，等价把整个文件混入三遍——与参考实现/K 常量保持一致；
//   ok=false 表示 seek/read 失败（文件被移动、权限不足等）或读到的字节数不足。
QString UploadTask::computeHash(QFile &file, const QString &name, qint64 size, bool &ok) const
{
    ok = false;
    quint64 h = kFnvOffset;
    auto mix = [&h](const char *p, qint64 n) {
        for (qint64 i = 0; i < n; ++i)
        {
            h ^= static_cast<unsigned char>(p[i]);
            h *= kFnvPrime;
        }
    };
    QByteArray nb = name.toUtf8();
    mix(nb.constData(), nb.size());
    QByteArray sz = QString("-%1-").arg(size).toUtf8();
    mix(sz.constData(), sz.size());

    const qint64 K = 1024 * 1024;
    qint64 offsets[3];
    offsets[0] = 0;
    offsets[1] = (size > K) ? (size / 2 - K / 2) : 0;
    offsets[2] = (size > K) ? (size - K) : 0;
    for (int i = 0; i < 3; ++i)
    {
        qint64 off = offsets[i];
        if (off < 0)
            continue;
        qint64 got = qMin(K, size - off);
        if (got <= 0)
            continue;
        if (!file.seek(off))
            return QString();
        QByteArray buf = file.read(got);
        if (buf.size() != got)
            return QString();
        mix(buf.constData(), buf.size());
    }
    ok = true;
    return QString::number(h, 16).rightJustified(16, QLatin1Char('0'));
}

// 计算全文件 MD5：用于上传时作为可选 md5 参数，服务端在合并前做全量校验，
// 弥补 FNV-1a 首/中/尾抽样标识无法发现文件内部损坏或被替换的不足。
QString UploadTask::computeFullMd5(QFile &file, bool &ok) const
{
    ok = false;
    if (!file.seek(0))
        return QString();
    QCryptographicHash h(QCryptographicHash::Md5);
    char buf[256 * 1024];
    for (;;)
    {
        qint64 n = file.read(buf, sizeof(buf));
        if (n < 0)
            return QString();
        if (n == 0)
            break;
        h.addData(buf, n);
    }
    if (!file.seek(0))
        return QString();
    ok = true;
    return QString::fromLatin1(h.result().toHex());
}

// 区间合并（保持 ranges 升序、互不重叠、相邻已合并）：
//   先原样保留完全在 one 之前的区间；遇到与 one 相邻/重叠的区间就扩展 one 的起止；
//   其余在 one 之后的区间接到后面；最后把合并后的 one 按序插入。
// 区间是闭区间：r.end+1 与下一段 start 相等也算相邻，必须合并。
void UploadTask::mergeInto(QVector<Range> &ranges, Range one)
{
    QVector<Range> out;
    bool placed = false;
    for (const Range &r : ranges)
    {
        if (r.end + 1 < one.start)
        {
            out.push_back(r);
        }
        else if (one.end + 1 < r.start)
        {
            if (!placed)
            {
                out.push_back(one);
                placed = true;
            }
            out.push_back(r);
        }
        else
        {
            one.start = qMin(one.start, r.start);
            one.end = qMax(one.end, r.end);
        }
    }
    if (!placed)
        out.push_back(one);
    ranges = out;
}

// 解析服务端 /upload/status 的纯文本响应：
//   形如 "0-1048575,2097152-3145727"，空串表示没有断点；
//   每段按 '-' 拆成 start/end 两个非负数且 start<=end，非法段直接忽略；
//   逐段 mergeInto 成有序不重叠区间表（服务器本就有序，这里再兜底保证）。
QVector<UploadTask::Range> UploadTask::parseRanges(const QString &text)
{
    QVector<Range> out;
    const QStringList parts = text.trimmed().split(',', Qt::SkipEmptyParts);
    for (const QString &p : parts)
    {
        QString t = p.trimmed();
        if (t.isEmpty())
            continue;
        QStringList ab = t.split('-');
        if (ab.size() != 2)
            continue;
        bool ok1 = false, ok2 = false;
        qint64 a = ab[0].trimmed().toLongLong(&ok1);
        qint64 b = ab[1].trimmed().toLongLong(&ok2);
        if (ok1 && ok2 && a >= 0 && b >= a)
        {
            Range r;
            r.start = a;
            r.end = b;
            mergeInto(out, r);
        }
    }
    return out;
}

// 已收总字节数：各闭区间长度 (end - start + 1) 求和。
qint64 UploadTask::coveredBytes(const QVector<Range> &ranges)
{
    qint64 sum = 0;
    for (const Range &r : ranges)
        sum += (r.end - r.start + 1);
    return sum;
}

// 求缺失区间：用已收区间“挖掉” [0, total-1]，返回仍需上传的空白闭区间（升序）。
// 例如已收 0-8388607、total=20971520 → 返回 [8388608, 20971519] 一段。
// 用于支持乱序/部分断点：客户端只补空洞，不重传已确认的区间。
QVector<UploadTask::Range> UploadTask::missingGaps(const QVector<Range> &ranges, qint64 total)
{
    QVector<Range> gaps;
    qint64 pos = 0;
    for (const Range &r : ranges)
    {
        if (r.start > pos)
        {
            Range g;
            g.start = pos;
            g.end = qMin(r.start - 1, total - 1);
            if (g.start <= g.end)
                gaps.push_back(g);
        }
        pos = qMax(pos, r.end + 1);
        if (pos >= total)
            break;
    }
    if (pos < total)
    {
        Range g;
        g.start = pos;
        g.end = total - 1;
        gaps.push_back(g);
    }
    return gaps;
}

// 上传入口：
//   1) 校验服务器地址（必须是 http/https 且有 host），只保留 scheme://host[:port] 做 m_baseUrl；
//   2) 校验本地文件（存在、普通文件、大小>0；0 字节服务端接口不支持）；
//   3) chunkSize 限制 64KB~16MB（界面默认传 1MB），retries 限制 0~10（界面默认 3）；
//   4) 打开本地文件只读 → computeHash 算标识 → 进入 Probing → requestStatus(true)。
// 任何一步失败都同步 emit failed（此时 isBusy 仍为 false），不会留下半初始化状态。
void UploadTask::start(const QUrl &serverAddress, const QString &localFile, qint64 chunkSize, int retries)
{
    if (m_state == Probing || m_state == Uploading)
    {
        emit failed("已有上传任务在进行");
        return;
    }
    resetTransient();
    m_state = Idle;

    if (!serverAddress.isValid() || serverAddress.host().isEmpty() ||
        (serverAddress.scheme() != "http" && serverAddress.scheme() != "https"))
    {
        emit failed("服务器地址无效：请填写完整地址，例如 http://192.168.137.227:10086");
        return;
    }
    QString base = serverAddress.scheme() + "://" + serverAddress.host();
    if (serverAddress.port() != -1)
        base += ":" + QString::number(serverAddress.port());
    m_baseUrl = base;

    QString path = localFile.trimmed();
    if (path.isEmpty())
    {
        emit failed("请先选择要上传的本地文件");
        return;
    }
    QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile())
    {
        emit failed("找不到本地文件：" + path);
        return;
    }
    qint64 sz = fi.size();
    if (sz <= 0)
    {
        emit failed("空文件（0 字节）不支持断点续传上传接口，请换非空文件或改用网页上传");
        return;
    }

    m_localPath = fi.absoluteFilePath();
    m_fileName = fi.fileName();
    m_total = sz;
    m_chunkSize = qBound<qint64>(qint64(64 * 1024), chunkSize, qint64(16 * 1024 * 1024)); // 分片限制 64KB~16MB（与参考上限一致）
    m_retries = qBound(0, retries, 10); // 重试次数限制 0~10（参考客户端同样上限）

    m_file.setFileName(m_localPath);
    if (!m_file.open(QIODevice::ReadOnly))
    {
        emit failed("无法读取本地文件：" + m_file.errorString());
        return;
    }

    emit logMessage(QString("正在计算文件标识（抽样首/中/尾各最多 1MB）：%1（%2 字节）...").arg(m_fileName).arg(m_total));
    bool ok = false;
    m_hash = computeHash(m_file, m_fileName, m_total, ok);
    if (!ok || m_hash.isEmpty())
    {
        m_file.close();
        emit failed("读取本地文件失败（计算文件标识时出错）");
        return;
    }

    emit logMessage(QString("正在计算全文件 MD5（用于服务端合并前校验）：%1（%2 字节）...").arg(m_fileName).arg(m_total));
    bool md5ok = false;
    m_md5 = computeFullMd5(m_file, md5ok);
    if (!md5ok || m_md5.isEmpty())
    {
        m_file.close();
        emit failed("读取本地文件失败（计算全文件 MD5 时出错）");
        return;
    }
    emit logMessage(QString("全文件 MD5：%1").arg(m_md5));

    m_state = Probing;
    emit logMessage(QString("服务器：%1；文件：%2；大小：%3 字节；标识：%4；分片：%5 KB；重试：%6")
                        .arg(m_baseUrl, m_fileName).arg(m_total).arg(m_hash)
                        .arg(m_chunkSize / 1024).arg(m_retries));
    emit statusChanged("正在查询服务端已收进度...");
    requestStatus(true);
}

// 发进度查询：GET <base>/upload/status?hash=<hash>，结果由 onReplyFinished 分派到 handleStatus。
// firstTime 只用于日志区分“首次探测”/“暂停后继续/续传重查”。
bool UploadTask::requestStatus(bool firstTime)
{
    m_firstStatus = firstTime;
    QString urlStr = m_baseUrl + "/upload/status?hash=" +
                     enc(m_hash);
    QNetworkRequest req = makeHttpRequest(QUrl(urlStr), m_cookie);
    m_reqKind = StatusRequest;
    QNetworkReply *reply = m_manager.get(req);
    m_reply = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply]() { onReplyFinished(reply); });
    return true;
}

// 所有网络请求（查进度 GET / 分片 POST）的统一 finished 回调：
//   - 若 reply 不是当前 m_reply（已被暂停/取消/新请求替换）→ 直接释放，不处理；
//   - 取出 HTTP 状态码、Qt 网络错误、响应正文（服务端返回纯文本）；
//   - 暂停/取消/空闲状态下的迟到回调一律忽略；
//   - 按请求类型分派：handleStatus / handleChunk。
void UploadTask::onReplyFinished(QNetworkReply *reply)
{
    if (reply != m_reply)
    {
        reply->deleteLater();
        return;
    }
    m_reply = nullptr;
    RequestKind kind = m_reqKind;
    m_reqKind = NoRequest;
    int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    QNetworkReply::NetworkError err = reply->error();
    QString errStr = reply->errorString();
    QString text = QString::fromUtf8(reply->readAll()).trimmed();
    reply->deleteLater();

    if (m_state == Paused || m_state == Canceling || m_state == Idle)
        return;

    if (kind == StatusRequest)
        handleStatus(status, err, errStr, text);
    else if (kind == ChunkRequest)
        handleChunk(status, err, errStr, text);
}

// 处理进度查询结果：
//   1) 网络错误或非 200 → fail（带 friendlyError 中文提示）；
//   2) parseRanges 解析已收区间 → existing=coveredBytes；
//   3) 若 existing>本地大小 → 标识冲突（不同内容/大小撞了同一 hash，或本地文件被改过），提示清理服务端断点；
//   4) 记录 m_done=m_lastBytes=existing，emit metaReady + progress 让界面显示断点；
//   5) missingGaps 算缺口：若无缺口且 existing==total → 认为服务端已完成合并，finishSuccess；
//   6) 否则设置起点/重试计数/清零在途字节，进入 Uploading 并启动 200ms 定时器，发第一片。
void UploadTask::handleStatus(int status, QNetworkReply::NetworkError err, const QString &errStr, const QString &text)
{
    if (err != QNetworkReply::NoError || status != 200)
    {
        fail("查询服务端进度失败：" + friendlyError(status, err, errStr, text));
        return;
    }
    QVector<Range> ranges = parseRanges(text);
    qint64 existing = coveredBytes(ranges);
    if (existing > m_total)
    {
        fail(QString("服务端已有区间 %1 字节，超过本地文件大小 %2 字节（标识冲突：可能此前用不同内容/大小占用同一标识）；"
                     "可在服务端清理 filedir/.upload/ 下对应断点后重试")
                 .arg(existing).arg(m_total));
        return;
    }

    m_done = existing;
    emit metaReady(m_hash, m_fileName, m_total, existing);
    emit progress(existing, m_total, 0.0);

    if (m_firstStatus)
    {
        if (existing > 0)
            emit logMessage(QString("检测到服务端断点：已收 %1 / %2 字节（%3 段），将断点续传").arg(existing).arg(m_total).arg(ranges.size()));
        else
            emit logMessage("服务端尚无该文件断点，将从头开始上传");
    }
    else
    {
        emit logMessage(QString("继续上传：服务端已收 %1 / %2 字节（%3 段）").arg(existing).arg(m_total).arg(ranges.size()));
    }

    m_missing = missingGaps(ranges, m_total);
    if (m_missing.isEmpty())
    {
        if (existing >= m_total)
        {
            emit logMessage("服务端区间已覆盖整个文件，服务端应已完成合并");
            finishSuccess();
            return;
        }
        fail("内部错误：计算上传区间失败（没有缺失区间但已收字节不足）");
        return;
    }

    m_gapIndex = 0;
    m_pos = m_missing[0].start;
    m_attempt = 0;
    m_inflightSent = 0;
    m_state = Uploading;
    m_speed.reset(existing);
    m_tick.start();
    emit statusChanged(QString("上传中（%1 KB/片，%2）...")
                           .arg(m_chunkSize / 1024)
                           .arg(existing > 0 ? "断点续传" : "新上传"));
    uploadNextChunk();
}

// 发下一个分片（需要状态 Uploading、且当前无在途请求）：
//   1) 若 m_pos 已超过当前缺口末尾，就跳到下一个缺口；缺口用完但 done<total → 报区间异常；
//   2) 取 min(chunkSize, 缺口剩余) 为本片长度；seek 本地文件到 m_pos 读 len 字节（读不满直接 fail）；
//   3) POST <base>/upload?hash=&name=&total=&start=<m_pos>，Content-Type: application/octet-stream；
//   4) uploadProgress 信号更新 m_inflightSent（用于界面流畅显示本片发送进度）；
//   5) finished 统一走 onReplyFinished→handleChunk。
void UploadTask::uploadNextChunk()
{
    if (m_state != Uploading || m_reply)
        return;
    if (!advanceGap())
    {
        if (m_done >= m_total)
            finishSuccess();
        else
            fail(QString("上传区间异常：已传 %1 / %2 但已无缺失区间").arg(m_done).arg(m_total));
        return;
    }

    qint64 gapEnd = m_missing[m_gapIndex].end;
    qint64 len = qMin(m_chunkSize, gapEnd - m_pos + 1);
    if (len <= 0)
    {
        fail("分片长度计算异常");
        return;
    }
    if (!m_file.seek(m_pos))
    {
        fail("读取本地文件失败：" + m_file.errorString());
        return;
    }
    QByteArray data = m_file.read(len);
    if (data.size() != len)
    {
        fail(QString("读取本地文件失败（偏移 %1，期望 %2 字节，实际读到 %3 字节）").arg(m_pos).arg(len).arg(data.size()));
        return;
    }

    m_chunkStart = m_pos;
    m_chunkLen = len;
    m_chunkData = data;
    m_inflightSent = 0;

    QString urlStr = m_baseUrl + "/upload?hash=" + enc(m_hash) +
                     "&name=" + enc(m_fileName) +
                     "&total=" + QString::number(m_total) +
                     "&start=" + QString::number(m_chunkStart) +
                     "&md5=" + m_md5;
    // md5 为可选参数：非空时服务端在合并 .part 前计算全文件摘要并比对，不一致则拒绝落盘
    QNetworkRequest req = makeHttpRequest(QUrl(urlStr), m_cookie);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QLatin1String("application/octet-stream"));

    m_reqKind = ChunkRequest;
    QNetworkReply *reply = m_manager.post(req, m_chunkData);
    m_reply = reply;
    connect(reply, &QNetworkReply::uploadProgress, this, [this, reply](qint64 sent, qint64 total) {
        Q_UNUSED(total);
        if (reply != m_reply || m_state != Uploading)
            return;
        m_inflightSent = qBound<qint64>(0, sent, m_chunkLen);
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply]() { onReplyFinished(reply); });
}

// 处理一片上传的响应：
//   - 成功条件：无网络错误、HTTP 200、且响应正文以 "OK" 开头（服务端纯文本：OK 分片已接收 / OK 上传完成 / ERR …）；
//   - 失败：未超过 m_retries → 记日志、清零在途进度、m_retryTimer 按 400ms×次数退避后重发同一片；
//           超过重试 → fail，并说明已确认分片保留在服务端，重新点开始可断点续传；
//   - 成功：清重试计数/在途字节，m_done+=本片长度，m_pos 前移，推进到下一个缺口；
//   - 若 m_done>=total：只有响应包含“上传完成”才算成功；否则明确报错（不把“发完”当成功）；
//   - 否则更新状态文字为百分比并继续 uploadNextChunk()。
void UploadTask::handleChunk(int status, QNetworkReply::NetworkError err, const QString &errStr, const QString &text)
{
    bool ok = (err == QNetworkReply::NoError && status == 200 && text.startsWith("OK"));
    if (!ok && (text.contains(QStringLiteral("MD5")) || text.contains(QStringLiteral("未登录"))))
    {
        // 服务端明确拒绝（内容校验失败 / 未登录）：重试同一片没有意义，直接提示原因
        fail(text.isEmpty() ? QStringLiteral("服务端拒绝上传") : text);
        return;
    }
    if (!ok && text.contains(QStringLiteral("MD5")))
    {
        // 服务端校验失败时已清理该 hash 的全部分片，重试同一片没有意义，直接提示重新上传
        fail("服务端全文件 MD5 校验不一致，服务端分片已清理，请检查本地文件后重新上传");
        return;
    }
    if (!ok)
    {
        QString why = friendlyError(status, err, errStr, text);
        if (m_attempt < m_retries)
        {
            m_attempt++;
            emit logMessage(QString("分片 [%1, %2) 上传失败（%3），第 %4/%5 次重试...")
                                .arg(m_chunkStart).arg(m_chunkStart + m_chunkLen).arg(why).arg(m_attempt).arg(m_retries));
            m_inflightSent = 0;
            m_retryTimer.start(400 * m_attempt); // 退避：400ms×重试次数后重发同一片
            return;
        }
        fail(QString("分片 [%1, %2) 上传失败：%3。已确认的分片进度会保留在服务端，重试时可断点续传")
                 .arg(m_chunkStart).arg(m_chunkStart + m_chunkLen).arg(why));
        return;
    }

    m_attempt = 0;
    m_inflightSent = 0;
    m_lastResponse = text;
    m_done += m_chunkLen;
    m_chunkData.clear();
    m_pos += m_chunkLen;
    emit progress(m_done, m_total, m_speed.lastMbps());

    advanceGap();

    if (m_done >= m_total)
    {
        if (text.contains(QStringLiteral("上传完成")))
        {
            finishSuccess();
        }
        else
        {
            fail("所有分片已发送，但服务端未返回「上传完成」确认（响应：" +
                 (text.isEmpty() ? QString("空") : text) + "）。请检查服务端日志或刷新网页文件列表确认是否已出现该文件");
        }
        return;
    }

    if (m_gapIndex >= m_missing.size())
    {
        fail(QString("上传区间异常：已传 %1 / %2 字节但缺失区间已用尽").arg(m_done).arg(m_total));
        return;
    }

    emit statusChanged(QString("上传中… %1%（%2 / %3 字节）")
                           .arg(double(m_done) * 100.0 / double(m_total), 0, 'f', 1)
                           .arg(m_done).arg(m_total));
    uploadNextChunk();
}

// 暂停（Uploading 或 Probing 都可暂停）：
//   状态置 Paused、停进度/重试定时器、abort 在途请求；m_done 保留最后服务端已确认的字节，
//   未发完的当前片丢弃（服务端不会记录未完整收到的片）；发 paused 信号，界面切到“继续”。
void UploadTask::pause()
{
    if (m_state != Uploading && m_state != Probing)
        return;
    m_state = Paused;
    m_tick.stop();
    m_retryTimer.stop();
    abortReply();
    m_inflightSent = 0;
    m_attempt = 0;
    emit logMessage("已暂停上传（已确认完成的分片保留在服务端，点「继续」会重新查询进度并从断点续传）");
    emit statusChanged("已暂停");
    emit paused();
}

// 继续（仅 Paused 可调）：
//   状态回 Probing，清空上次响应，再发一次 GET /upload/status（firstTime=false）。
//   以服务端实际保留的区间为准重新计算缺口——暂停/断网期间服务端可能已保存部分片，
//   这样能避免重复传已落盘的分片；若是本地文件已关/无 hash 则失败提示重新选择文件。
void UploadTask::resume()
{
    if (m_state != Paused)
        return;
    if (m_hash.isEmpty() || !m_file.isOpen())
    {
        emit failed("没有可继续的上传任务，请重新选择本地文件");
        return;
    }
    m_state = Probing;
    m_lastResponse.clear();
    emit logMessage("继续上传：正在重新查询服务端断点...");
    emit statusChanged("正在查询服务端断点...");
    requestStatus(false);
}

// 取消上传：
//   停定时器、abort 在途请求、关本地文件、清区间与缓存；
//   另发 POST /upload/abort?hash=xxx 让服务端删除该文件的 .part/.meta/.ranges（对齐网页取消上传），
//   这个清理请求异步执行，失败只记日志不影响界面复位；最后 emit canceled。
void UploadTask::cancel()
{
    if (m_state == Idle)
        return;
    m_state = Canceling;
    clearRunState();
    // 与服务端 /upload/abort 对齐：取消上传时清理该 hash 的 .part/.meta/.ranges
    if (!m_hash.isEmpty() && !m_baseUrl.isEmpty())
    {
        QNetworkRequest req = makeHttpRequest(QUrl(m_baseUrl + "/upload/abort?hash=" + enc(m_hash)), m_cookie);
        // 取消上传会删除服务端暂存文件，属于非安全操作，按服务端要求用 POST 而非 GET
        QNetworkReply *r = m_manager.post(req, QByteArray());
        connect(r, &QNetworkReply::finished, this, [this, r]() {
            if (r->error() != QNetworkReply::NoError)
                emit logMessage("清理服务端断点失败：" + r->errorString() + "（不影响后续重新上传）");
            else
                emit logMessage("已清理服务端该文件的断点（" + m_hash + "）");
            r->deleteLater();
        });
    }
    emit logMessage("已取消上传");
    emit statusChanged("已取消");
    emit canceled();
}

// 成功收尾：停定时器、关本地文件、m_done=m_total；
// emit 最终 100% 进度、完成日志（提示文件在服务端 filedir/<文件名>）、状态/finished。
void UploadTask::finishSuccess()
{
    m_tick.stop();
    m_retryTimer.stop();
    m_state = Idle;
    if (m_file.isOpen())
        m_file.close();
    m_done = m_total;
    m_inflightSent = 0;
    emit progress(m_total, m_total, 0.0);
    emit logMessage(QString("上传完成：%1（%2 字节）已保存到服务端 filedir/%1")
                        .arg(m_fileName).arg(m_total));
    emit statusChanged("上传完成");
    emit finished(m_fileName, m_total);
}

// 失败收尾：停定时器、abort 在途请求、关本地文件、清区间缓存，状态回 Idle；
// 注意：**不调用 /upload/abort**，服务端已确认的分片保留，用户重新点开始同一文件可续传；
// 记录失败日志/状态并 emit failed(why)。
void UploadTask::fail(const QString &why)
{
    if (m_state == Idle)
        return;
    m_state = Canceling;
    clearRunState();
    emit logMessage("上传失败：" + why);
    emit statusChanged("失败：" + why);
    emit failed(why);
}

// 200ms 定时统计：cur = min(total, 已确认 m_done + 当前在途已发 m_inflightSent)；
// 用两次 tick 之间 cur 的增量 / 时间差算 MB/s（1MB=1024*1024），clamp 后 emit progress。
// 这样即使在 4MB 大分片发送途中，界面也能每 200ms 更新已上传 MB 与速度。
void UploadTask::onTick()
{
    if (m_state != Uploading)
        return;
    qint64 cur = qMin(m_total, m_done + m_inflightSent);
    double mbps = m_speed.update(cur);
    emit progress(cur, m_total, mbps);
}
