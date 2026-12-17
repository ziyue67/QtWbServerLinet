// 文件：uploadtask.cpp
// 作用：UploadTask 的实现（事件驱动状态机，全部在主线程异步执行）：
//   start() → computeHash() → Probing → GET /upload/status
//     → handleStatus() 解析区间、算缺失缺口
//     → Uploading → uploadNextChunk() 逐片 POST /upload
//       → handleChunk()：失败重试（可暂停/取消打断）、成功累加 done 并推下一片
//       → 最后一片收到 "上传完成" → finishSuccess()
//   暂停 abort 在途请求保留服务端已完成片；继续重新查 status；取消额外调 /upload/abort。
#include "uploadtask.h"
#include <QFileInfo>
#include <QNetworkRequest>
#include <QUrl>
#include <QDebug>
#include <algorithm>

static QString enc(const QString &s) { return QString::fromLatin1(QUrl::toPercentEncoding(s)); } // URL 编码
static const quint64 kFnvOffset = 1469598103934665603ULL;                                        // 与 server client/upload_client.cpp 完全一致
static const quint64 kFnvPrime = 1099511628211ULL;                                               // 与 server client/upload_client.cpp 完全一致
// 构造函数：
//   - m_tick 每 200ms 触发一次 onTick() 计算并上报进度/速度；
//   - m_retryTimer 单次定时器：分片失败退避到点后，如果仍处于 Uploading 且没有在途请求，
//     重新调用 uploadNextChunk() 发同一片。
UploadTask::UploadTask(QObject *parent) : QObject(parent)
{
    m_tick.setInterval(200);                                       // 200ms 速度/进度统计定时器
    connect(&m_tick, &QTimer::timeout, this, &UploadTask::onTick); // 200ms 速度/进度统计定时器
    m_retryTimer.setSingleShot(true);                              // 失败重试定时器
    connect(&m_retryTimer, &QTimer::timeout, this, [this] {        // 失败退避到点后，如果仍处于 Uploading 且没有在途请求，重新发同一片
        if (m_state == Uploading && !m_reply)
        {                      // 仍处于上传中且没有在途请求
            uploadNextChunk(); // 发同一片
        }
    });
}

// 析构：停止所有定时器；若有在途请求先 abort；关闭本地文件。
// 注意：不调用 /upload/abort，服务端已收到的分片保留，下次选同一文件还能续传。
UploadTask::~UploadTask()
{
    m_tick.stop();       // 停定时器
    m_retryTimer.stop(); // 停定时器
    abortReply();        // 中止在途请求
    if (m_file.isOpen())
        m_file.close(); // 关闭文件
}
// 把底层错误翻译成用户能直接照做的中文提示：
//   - ConnectionRefused → 服务端没启动或端口错；HostNotFound → 地址拼写错；
//     Timeout/RemoteHostClosed → 网络/服务中断；
//   - HTTP 401/403/404 附排查建议（是否连到别的服务/端口）；
//   - 有响应正文（例如服务端 "ERR 分片参数非法"）时原样带上，方便对照服务端日志。
QString UploadTask::friendlyError(int status, QNetworkReply::NetworkError err,
                                  const QString &errStr, const QString &body)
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
        return errStr.isEmpty() ? "网络错误" : errStr; // 其他网络错误直接原样返回
    }
    QString hint; // 根据状态码和错误信息生成提示
    // 根据状态码和错误信息生成提示
    if (status == 401 || status == 403) // HTTP 401/403 错误码表示未授权或禁止访问
        hint = "（服务端拒绝访问，检查是否连到了别的网站/端口）";
    else if (status == 404) // HTTP 404 错误码表示未找到资源
        hint = "（接口不存在：检查服务器地址端口是否正确、是否为本项目服务端）";
    if (!body.isEmpty())
    {                                                                // 如果响应正文不为空，附上正文内容
        return QString("HTTP %1%s：%2").arg(status).arg(hint, body); // 返回带有状态码、提示和正文的错误信息
    }
    return QString("HTTP %1%2").arg(status).arg(hint); // 返回带有状态码和提示的错误信息
}

// 中止当前在途请求：先置空成员并断开信号，再 abort+deleteLater，避免回调重入。
void UploadTask::abortReply()
{
    if (!m_reply)
    { // 没有在途请求
        return;
    }
    QNetworkReply *r = m_reply; // 先保存当前在途请求指针
    m_reply = nullptr;          // 置空成员，避免回调重入
    r->disconnect(this);        // 断开信号，避免回调重入
    r->abort();                 // 中止请求
    r->deleteLater();           // 延迟删除请求对象，避免立即销毁导致潜在问题
}
// 取消/失败共用收尾：停定时器、中止请求、关文件、清运行缓存并回 Idle（不动服务端断点）。
void UploadTask::clearRunState()
{
    m_tick.stop();       // 停定时器
    m_retryTimer.stop(); // 停定时器
    abortReply();        // 中止在途请求
    if (m_file.isOpen())
        m_file.close(); // 关闭文件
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
    m_tick.stop();       // 停定时器
    m_retryTimer.stop(); // 停定时器
    abortReply();        // 中止在途请求
    if (m_file.isOpen())
        m_file.close();     // 关闭文件
    m_reqKind = NoRequest;  //  当前在途请求类型
    m_chunkData.clear();    //  当前分片数据
    m_missing.clear();      //  缺口区间队列
    m_chunkStart = 0;       //  当前分片起始偏移
    m_chunkLen = 0;         //  当前分片长度
    m_inflightSent = 0;     //  当前在途分片已发字节数
    m_gapIndex = 0;         //  当前缺口区间索引
    m_pos = 0;              //  当前缺口区间起点
    m_attempt = 0;          //  当前分片失败重试次数
    m_done = 0;             //  已确认字节数（服务端已收+在途已发）
    m_speed.reset(0);       //  速度计重置
    m_lastResponse.clear(); //  最近一次分片响应文本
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
    quint64 h = kFnvOffset; // FNV-1a 64 初始值（必须用无符号 64 位，避免溢出为负数）
    // 先混入文件名 UTF-8 字节
    auto mix = [&h](const char *p, qint64 n) { // lambda 捕获 h 引用，混入 n 个字节
        for (qint64 i = 0; i < n; ++i)         // 遍历字节
        {
            h ^= static_cast<unsigned char>(p[i]); // 异或混入字节
            h *= kFnvPrime;                        // 乘以素数，64 位自然溢出
        }
    };
    QByteArray nb = name.toUtf8();                             // 混入文件名 UTF-8 字节
    mix(nb.constData(), nb.size());                            // 混入文件名 UTF-8 字节
    QByteArray sz = QStringLiteral("-%1-").arg(size).toUtf8(); // 混入 "-大小-"
    mix(sz.constData(), sz.size());                            // 混入 "-大小-"

    const qint64 K = 1024 * 1024;                     // 1MB 抽样点大小
    qint64 offsets[3];                                // 三个抽样点偏移
    offsets[0] = 0;                                   // 第一个抽样点（文件头）
    offsets[1] = (size > K) ? (size / 2 - K / 2) : 0; // 第二个抽样点
    offsets[2] = (size > K) ? (size - K) : 0;         // 第三个抽样点
    for (int i = 0; i < 3; ++i)
    {                            // 遍历三个抽样点
        qint64 off = offsets[i]; // 当前抽样点偏移
        if (off < 0)
            continue;                     // 偏移小于 0，跳过
        qint64 got = qMin(K, size - off); // 计算实际读取字节数
        if (got <= 0)
            continue; // 实际读取字节数小于等于 0，跳过
        if (!file.seek(off))
            return QString();            // seek 失败，返回空字符串
        QByteArray buf = file.read(got); // 读取 got 字节
        if (buf.size() != got)
            return QString();             // 读取字节数不足，返回空字符串
        mix(buf.constData(), buf.size()); // 混入读取的字节
    }
    ok = true;                                                          // 成功计算哈希
    return QString::number(h, 16).rightJustified(16, QLatin1Char('0')); // 返回 16 位十六进制字符串，左侧补零
}

// 区间合并（保持 ranges 升序、互不重叠、相邻已合并）：
//   先原样保留完全在 one 之前的区间；遇到与 one 相邻/重叠的区间就扩展 one 的起止；
//   其余在 one 之后的区间接到后面；最后把合并后的 one 按序插入。
// 区间是闭区间：r.end+1 与下一段 start 相等也算相邻，必须合并。
void UploadTask::mergeInto(QVector<Range> &ranges, Range one)
{
    QVector<Range> out;  // 用于存储合并后的区间
    bool placed = false; // 标记是否已经合并
    for (const Range &r : ranges)
    { // 遍历已有区间
        if (r.end + 1 < one.start)
        {                     // 当前区间在 one 之前，直接加入输出
            out.push_back(r); // 当前区间在 one 之前，直接加入输出
        }
        else if (one.end + 1 < r.start)
        { // 当前区间在 one 之后，直接加入输出
            if (!placed)
            {                       // 如果 one 还没有被放置，先放置 one
                out.push_back(one); // 放置 one
                placed = true;      // 标记 one 已经被放置
            }
            out.push_back(r); // 当前区间在 one 之后，直接加入输出
        }
        else
        {
            one.start = qMin(one.start, r.start); // 当前区间与 one 相邻或重叠，扩展 one 的起点
            one.end = qMax(one.end, r.end);       // 当前区间与 one 相邻或重叠，扩展 one 的终点
        }
    }
    if (!placed)
    {                       // 如果 one 还没有被放置，放置 one
        out.push_back(one); // 放置 one
    }
    ranges = out; // 将合并后的区间赋值回 ranges
}
// 解析服务端 /upload/status 的纯文本响应：
//   形如 "0-1048575,2097152-3145727"，空串表示没有断点；
//   每段按 '-' 拆成 start/end 两个非负数且 start<=end，非法段直接忽略；
//   逐段 mergeInto 成有序不重叠区间表（服务器本就有序，这里再兜底保证）。
QVector<UploadTask::Range> UploadTask::parseRanges(const QString &text)
{
    QVector<Range> out;                                                      // 用于存储解析后的区间
    const QStringList parts = text.trimmed().split(',', Qt::SkipEmptyParts); // 按逗号拆分成多个部分
    for (const QString &p : parts)
    {
        QString t = p.trimmed(); // 去除前后空白
        if (t.isEmpty())
            continue;                  // 如果部分为空，跳过
        QStringList ab = t.split('-'); // 按 '-' 拆分成 start 和 end
        if (ab.size() != 2)
            continue;                                // 如果部分不包含两个元素，跳过
        bool ok1 = false, ok2 = false;               // 标记 start 和 end 是否成功转换为整数
        qint64 a = ab[0].trimmed().toLongLong(&ok1); // 转换 start 为整数
        qint64 b = ab[1].trimmed().toLongLong(&ok2); // 转换 end 为整数
        if (ok1 && ok2 && a >= 0 && b >= a)
        {                      // 如果转换成功且 start 和 end 非负且 start <= end
            Range r;           // 创建一个新的区间
            r.start = a;       // 设置区间的起点
            r.end = b;         // 设置区间的终点
            mergeInto(out, r); // 将区间合并到输出中
        }
    }
    return out; // 返回解析后的区间列表
}
// 已收总字节数：各闭区间长度 (end - start + 1) 求和。
qint64 UploadTask::coveredBytes(const QVector<Range> &ranges)
{
    qint64 sum = 0;
    for (const Range &r : ranges)
    {
        sum += (r.end - r.start + 1); // 累加每个区间的长度
    }
    return sum; // 返回已收总字节数
}

// 求缺失区间：用已收区间“挖掉” [0, total-1]，返回仍需上传的空白闭区间（升序）。
// 例如已收 0-8388607、total=20971520 → 返回 [8388608, 20971519] 一段。
// 用于支持乱序/部分断点：客户端只补空洞，不重传已确认的区间。
QVector<UploadTask::Range> UploadTask::missingGaps(const QVector<Range> &ranges, qint64 total)
{
    QVector<Range> gaps;          // 用于存储缺失的区间
    qint64 pos = 0;               // 当前缺失区间的起点，初始为 0
    for (const Range &r : ranges) // 遍历已收区间
    {
        if (r.start > pos)
        {                                         // 如果当前已收区间的起点大于 pos，说明存在缺失区间
            Range g;                              // 创建一个新的缺失区间
            g.start = pos;                        // 设置缺失区间的起点为 pos
            g.end = qMin(r.start - 1, total - 1); // 设置缺失区间的终点为当前已收区间的起点减一，且不超过 total-1
            if (g.start <= g.end)
            {                      // 如果缺失区间的起点小于等于终点，说明存在有效的缺失区间
                gaps.push_back(g); // 将缺失区间加入 gaps
            }
        }
        pos = qMax(pos, r.end + 1); // 更新 pos 为当前已收区间的终点加一，确保下一个缺失区间从正确的位置开始
        if (pos >= total)
        {          // 如果 pos 已经大于等于 total，说明已经没有缺失区间了，直接返回 gaps
            break; // 退出循环
        }
    }
    if (pos < total)
    {
        Range g;           // 创建一个新的缺失区间
        g.start = pos;     // 设置缺失区间的起点为 pos
        g.end = total - 1; // 设置缺失区间的终点为 total-1
        gaps.push_back(g); // 将缺失区间加入 gaps
    }
    return gaps; // 返回缺失的区间列表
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
    {                                      // 已有上传任务在进行
        emit failed("已有上传任务在进行"); // 已有上传任务在进行
        return;
    }
    resetTransient(); // 清空一次任务的所有临时状态（请求、文件、区间队列、缓存）
    m_state = Idle;   // 状态置空闲，准备开始新任务
    if (!serverAddress.isValid() || serverAddress.host().isEmpty() ||
        (serverAddress.scheme() != "http" && serverAddress.scheme() != "https"))
    {
        emit failed("服务器地址无效：请填写完整地址，例如 http://192.168.137.227:10086");
        return;
    }
    // 只保留 scheme://host[:port] 做 m_baseUrl，去掉 path/query/fragment
    QString base = serverAddress.scheme() + "://" + serverAddress.host();
    if (serverAddress.port() != -1)                          // 如果端口不为 -1，则添加端口号
        base += ":" + QString::number(serverAddress.port()); // 添加端口号
    m_baseUrl = base;                                        // 设置基础 URL
    QString path = localFile.trimmed();                      // 去除本地文件路径的前后空白
    if (path.isEmpty())
    { // 如果本地文件路径为空，发出失败信号并返回
        emit failed("请先选择要上传的本地文件");
        return;
    }
    QFileInfo fi(path); // 创建 QFileInfo 对象获取文件信息
    if (!fi.exists() || !fi.isFile())
    {
        emit failed("找不到本地文件：" + path); // 如果文件不存在或不是普通文件，发出失败信号并返回
        return;
    }
    qint64 sz = fi.size(); // 获取文件大小
    if (sz <= 0)
    { // 如果文件大小小于等于 0，发出失败信号并返回
        emit failed("空文件（0 字节）不支持断点续传上传接口，请换非空文件或改用网页上传");
        return;
    }
    m_localPath = fi.absoluteFilePath();                                                  // 设置本地文件的绝对路径
    m_fileName = fi.fileName();                                                           // 记录文件名（参与标识计算，也是服务端保存名）
    m_file.setFileName(m_localPath);                                                      // 设置 QFile 对象的文件名
    m_total = sz;                                                                         // 设置总文件大小
    m_chunkSize = qBound<qint64>(qint64(64 * 1024), chunkSize, qint64(16 * 1024 * 1024)); // 分片限制 64KB~16MB（与参考上限一致）
    m_retries = qBound(0, retries, 10);                                                   // 重试次数限制 0~10（参考客户端同样上限）
    m_file.setFileName(m_localPath);                                                      // 设置 QFile 对象的文件名
    if (!m_file.open(QIODevice::ReadOnly))                                                // 打开本地文件只读
    {
        emit failed("无法读取本地文件：" + m_file.errorString());
        return;
    }
    emit logMessage(QString("正在计算文件标识（抽样首/中/尾各最多 1MB）：%1（%2 字节）...")
                        .arg(m_fileName)
                        .arg(m_total));                    //  显示计算文件标识的日志
    bool ok = false;                                       // 标记计算哈希是否成功
    m_hash = computeHash(m_file, m_fileName, m_total, ok); // 计算文件标识
    if (!ok || m_hash.isEmpty())
    {                   // 如果计算哈希失败或哈希为空，发出失败信号并返回
        m_file.close(); // 关闭文件
        emit failed("读取本地文件失败（计算文件标识时出错）");
        return;
    }
    m_state = Probing; // 状态置查询进度中
    emit logMessage(QString("服务器：%1；文件：%2；大小：%3 字节；标识：%4；分片：%5 KB；重试：%6")
                        .arg(m_baseUrl, m_fileName)
                        .arg(m_total)
                        .arg(m_hash)
                        .arg(m_chunkSize / 1024)
                        .arg(m_retries));            // 显示服务器、文件、大小、标识、分片大小和重试次数的日志
    emit statusChanged("正在查询服务端已收进度..."); // 显示状态改变的日志
    requestStatus(true);                             // 发进度查询请求，首次探测
}
// 发进度查询：GET <base>/upload/status?hash=<hash>，结果由 onReplyFinished 分派到 handleStatus。
// firstTime 只用于日志区分“首次探测”/“暂停后继续/续传重查”。
bool UploadTask::requestStatus(bool firstTime)
{
    m_firstStatus = firstTime;                                         // 记录是否首次探测
    QString urlStr = m_baseUrl + "/upload/status?hash=" + enc(m_hash); // 构建请求 URL
    QNetworkRequest req = makeHttpRequest(QUrl(urlStr));               // 创建网络请求对象
    m_reqKind = StatusRequest;                                         // 设置请求类型为进度查询
    QNetworkReply *reply = m_manager.get(req);                         // 发送 GET 请求
    m_reply = reply;                                                   // 保存当前请求的 QNetworkReply 对象
    connect(reply, &QNetworkReply::finished, this, [this, reply]()
            { onReplyFinished(reply); }); // 连接请求完成信号到回调函数
    return true;                          // 返回请求已发送
}
// 所有网络请求（查进度 GET / 分片 POST）的统一 finished 回调：
//   - 若 reply 不是当前 m_reply（已被暂停/取消/新请求替换）→ 直接释放，不处理；
//   - 取出 HTTP 状态码、Qt 网络错误、响应正文（服务端返回纯文本）；
//   - 暂停/取消/空闲状态下的迟到回调一律忽略；
//   - 按请求类型分派：handleStatus / handleChunk。
void UploadTask::onReplyFinished(QNetworkReply *reply)
{
    if (reply != m_reply)
    {                         // 如果 reply 不是当前的 m_reply，说明已经被暂停/取消/新请求替换，直接释放，不处理
        reply->deleteLater(); // 延迟删除 reply 对象
        return;
    }
    m_reply = nullptr;                                                               // 置空 m_reply，表示当前没有在途请求
    RequestKind kind = m_reqKind;                                                    // 保存当前请求类型
    m_reqKind = NoRequest;                                                           // 重置请求类型为无请求
    int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(); // 获取 HTTP 状态码
    QNetworkReply::NetworkError err = reply->error();                                // 获取 Qt 网络错误
    QString errStr = reply->errorString();                                           // 获取错误字符串
    QString text = QString::fromUtf8(reply->readAll()).trimmed();                    // 读取响应正文
    reply->deleteLater();                                                            // 释放本次请求
    if (m_state == Paused || m_state == Canceling || m_state == Idle)                // 暂停/取消/空闲状态忽略迟到回调
        return;
    if (kind == StatusRequest)                                                       // 查询服务端进度结果
        handleStatus(status, err, errStr, text);
    else if (kind == ChunkRequest)                                                   // 分片上传结果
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
    if (err != QNetworkReply::NoError || status != 200) // 如果有网络错误或 HTTP 状态码不是 200，说明查询服务端进度失败
    {
        fail("查询服务端进度失败：" + friendlyError(status, err, errStr, text)); // 发出失败信号，带上友好错误提示
        return;
    }
    // 如果没有错误且状态码是 200，继续处理响应
    QVector<Range> ranges = parseRanges(text); // 解析服务端返回的已收区间
    qint64 existing = coveredBytes(ranges);    // 计算已收总字节数
    if (existing > m_total)                    // 如果服务端已有的字节数超过本地文件大小，说明标识冲突（可能此前用不同内容/大小占用同一标识）
    {
        fail(QString("服务端已有区间 %1 字节，超过本地文件大小 %2 字节（标识冲突：可能此前用不同内容/大小占用同一标识）；"
                     "可在服务端清理 filedir/.upload/ 下对应断点后重试")
                 .arg(existing)
                 .arg(m_total)); // 发出失败信号，提示标识冲突
        return;                  // 返回
    }
    m_done = existing;                                     // 记录已确认字节数（服务端已收+在途已发）
    emit metaReady(m_hash, m_fileName, m_total, existing); // 发出元信息准备就绪信号，通知界面显示断点信息
    emit progress(existing, m_total, 0.0);                 // 发出进度信号，通知界面显示当前进度
    if (m_firstStatus)
    {

        // 首次状态更新，记录日志
        if (existing > 0)
            emit logMessage(QString("检测到服务端断点：已收 %1 / %2 字节（%3 段），将断点续传")
                                .arg(existing)
                                .arg(m_total)
                                .arg(ranges.size())); // 记录日志提示检测到服务端断点
        else
            emit logMessage("服务端尚无该文件断点，将从头开始上传"); // 记录日志提示服务端尚无断点，将从头开始上传
    }
    else
    {
        emit logMessage(QString("继续上传：服务端已收 %1 / %2 字节（%3 段）")
                            .arg(existing)
                            .arg(m_total)
                            .arg(ranges.size())); // 记录日志提示继续上传，显示服务端已收字节数和段数
    }
    m_missing = missingGaps(ranges, m_total); // 计算缺口区间，得到仍需上传的空白闭区间
    if (m_missing.isEmpty())
    {
        if (existing >= m_total)
        {
            emit logMessage("服务端区间已覆盖整个文件，服务端应已完成合并"); // 记录日志提示服务端区间已覆盖整个文件，服务端应已完成合并
            finishSuccess();                                                 // 发出上传完成信号，通知界面上传已完成
            return;                                                          // 返回
        }
        fail("内部错误：计算上传区间失败（没有缺失区间但已收字节不足）"); // 发出失败信号，提示内部错误：计算上传区间失败（没有缺失区间但已收字节不足）
        return;
    }
    m_gapIndex = 0;             // 设置当前缺口区间索引为 0
    m_pos = m_missing[0].start; // 设置当前缺口区间起点为第一个缺口的起点
    m_attempt = 0;              // 清零当前分片失败重试次数
    m_inflightSent = 0;         // 清零当前在途分片已发字节数
    m_state = Uploading;        // 状态置上传中
    m_speed.reset(existing);    // 速度计重置，已确认字节数作为初始值
    m_tick.start();             // 启动 200ms 定时器（保持构造函数设置的 200ms 间隔）
    // 发出状态改变信号，通知界面显示上传中状态
    emit statusChanged(QString("上传中（%1 KB/片，%2）...")
                           .arg(m_chunkSize / 1024)
                           .arg(existing > 0 ? "断点续传" : "新上传"));
    uploadNextChunk(); // 调用上传下一片的函数，开始上传缺口区间
}

// 发下一个分片（需要状态 Uploading、且当前无在途请求）：
//   1) 若 m_pos 已超过当前缺口末尾，就跳到下一个缺口；缺口用完但 done<total → 报区间异常；
//   2) 取 min(chunkSize, 缺口剩余) 为本片长度；seek 本地文件到 m_pos 读 len 字节（读不满直接 fail）；
//   3) POST <base>/upload?hash=&name=&total=&start=<m_pos>，Content-Type: application/octet-stream；
//   4) uploadProgress 信号更新 m_inflightSent（用于界面流畅显示本片发送进度）；
//   5) finished 统一走 onReplyFinished→handleChunk。
void UploadTask::uploadNextChunk()
{
    if (m_state != Uploading || m_reply) // 如果当前状态不是 Uploading 或者已有在途请求，直接返回
        return;
    if (!advanceGap()) // 如果当前缺口区间索引超过缺口列表大小，说明已传字节数超过总字节数，但缺失区间已用尽
    {
        if (m_done >= m_total) // 如果已传字节数达到或超过总字节数
            finishSuccess();   // 发出上传完成信号，通知界面上传已完成
        else
            fail(QString("上传区间异常：已传 %1 / %2 但已无缺失区间").arg(m_done).arg(m_total));
        // 发出失败信号，提示上传区间异常：已传字节数超过总字节数但缺失区间已用尽
        return;
    }
    qint64 gapEnd = m_missing[m_gapIndex].end;          // 获取当前缺口区间的末尾位置
    qint64 len = qMin(m_chunkSize, gapEnd - m_pos + 1); // 计算本片长度为分片大小和缺口剩余长度的最小值
    if (len <= 0)
    { // 如果本片长度小于等于 0，说明分片长度计算异常
        fail("分片长度计算异常");
        return;
    }
    if (!m_file.seek(m_pos))
    // 如果 seek 到当前缺口区间起点失败，说明无法读取本地文件
    {
        fail("读取本地文件失败：" + m_file.errorString());
        return;
    }
    QByteArray data = m_file.read(len); // 读取本片长度的字节数据
    if (data.size() != len)             // 如果读取的字节数不等于本片长度，说明读取文件失败
    {
        fail(QString("读取本地文件失败（偏移 %1，期望 %2 字节，实际读到 %3 字节）").arg(m_pos).arg(len).arg(data.size()));
        return;
    }
    m_chunkStart = m_pos; // 记录当前分片的起始位置
    m_chunkLen = len;     // 记录当前分片的长度
    m_chunkData = data;   // 记录当前分片的数据
    m_inflightSent = 0;   // 清零当前在途分片已发字节数
    QString urlStr = m_baseUrl + "/upload?hash=" + enc(m_hash) +
                     "&name=" + enc(m_fileName) +
                     "&total=" + QString::number(m_total) +
                     "&start=" + QString::number(m_chunkStart);
    // 构建上传分片的请求 URL，包含文件标识、文件名、总大小和当前分片起始位置
    QNetworkRequest req = makeHttpRequest(QUrl(urlStr));
    // 创建网络请求对象
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/octet-stream");
    m_reqKind = ChunkRequest;                                // 设置请求类型为分片上传
    QNetworkReply *reply = m_manager.post(req, m_chunkData); // 发送 POST 请求上传分片数据
    m_reply = reply;                                         // 保存当前请求的 QNetworkReply 对象
    connect(reply, &QNetworkReply::uploadProgress, this, [this, reply](qint64 sent, qint64 total){ // 连接上传进度信号到回调函数
        Q_UNUSED(total); // 忽略 total 参数
        if (reply != m_reply || m_state != Uploading) // 如果 reply 不是当前的 m_reply 或者当前状态不是 Uploading，说明已经被暂停/取消/新请求替换，直接返回
            return;
        m_inflightSent = qBound<qint64>(0, sent, m_chunkLen);  // 更新当前在途分片已发字节数，确保在 0 到本片长度之间
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply]()
            { onReplyFinished(reply); }); // 连接请求完成信号到回调函数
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
    // 成功条件：无网络错误、HTTP 200、且响应正文以 "OK" 开头
    bool ok = (err == QNetworkReply::NoError && status == 200 && text.startsWith("OK"));
    if (!ok)
    {
        QString why = friendlyError(status, err, errStr, text); // 获取友好错误提示
        if (m_attempt < m_retries)
        {
            m_attempt++;
            emit logMessage(QString("分片 [%1, %2) 上传失败（%3），第 %4/%5 次重试...")
                                .arg(m_chunkStart)
                                .arg(m_chunkStart + m_chunkLen)
                                .arg(why)
                                .arg(m_attempt)
                                .arg(m_retries)); // 记录日志提示分片上传失败及重试次数
            m_inflightSent = 0;                   // 清零在途已发字节数
            m_retryTimer.start(400 * m_attempt);  // 启动重试定时器，按 400ms×次数退避后重发同一片
            return;
        }
        fail(QString("分片 [%1, %2) 上传失败：%3。已确认的分片进度会保留在服务端，重试时可断点续传")
                 .arg(m_chunkStart)
                 .arg(m_chunkStart + m_chunkLen)
                 .arg(why)); // 发出失败信号，提示分片上传失败及已确认的分片进度会保留在服务端
        return;
    }
    m_attempt = 0;                                      // 清零当前分片失败重试次数
    m_inflightSent = 0;                                 // 清零当前在途分片已发字节数
    m_chunkData.clear();                                // 释放已成功上传的分片缓存
    m_lastResponse = text;                              // 记录最近一次分片响应文本
    m_done += m_chunkLen;                               // 更新已确认字节数
    m_pos += m_chunkLen;                                // 前移当前缺口区间起点
    emit progress(m_done, m_total, m_speed.lastMbps()); // 发出进度信号，通知界面显示当前进度和速度
    advanceGap();                                       // 推进到下一个缺口
    if (m_done >= m_total)
    {
        if (text.contains(QStringLiteral("上传完成")))
        // 如果响应正文包含“上传完成”，说明服务端已确认上传完成
        {
            finishSuccess(); // 发出上传完成信号，通知界面上传已完成
        }
        else
        {
            fail("所有分片已发送，但服务端未返回「上传完成」确认（响应：" +
                 (text.isEmpty() ? QString("空") : text) + "）。请检查服务端日志或刷新网页文件列表确认是否已出现该文件");
            // 发出失败信号，提示所有分片已发送，但服务端未返回「上传完成」确认，并建议检查服务端日志或刷新网页文件列表确认是否已出现该文件
        }
        return;
    }
    if (m_gapIndex >= m_missing.size()) // 如果缺口区间索引超过缺口列表大小，说明已传字节数超过总字节数，但缺失区间已用尽
    {
        fail(QString("上传区间异常：已传 %1 / %2 字节但缺失区间已用尽").arg(m_done).arg(m_total));
        // 发出失败信号，提示上传区间异常：已传字节数超过总字节数但缺失区间已用尽
        return;
    }

    emit statusChanged(QString("上传中… %1%（%2 / %3 字节）")
                           .arg(double(m_done) * 100.0 / double(m_total), 0, 'f', 1)
                           .arg(m_done)
                           .arg(m_total));
    // 发出状态改变信号，通知界面显示上传中状态和当前进度百分比
    uploadNextChunk(); // 调用上传下一片的函数，继续上传缺口区间
}

// 暂停（Uploading 或 Probing 都可暂停）：
//   状态置 Paused、停进度/重试定时器、abort 在途请求；m_done 保留最后服务端已确认的字节，
//   未发完的当前片丢弃（服务端不会记录未完整收到的片）；发 paused 信号，界面切到“继续”。
void UploadTask::pause()
{
    if (m_state != Uploading && m_state != Probing)
        return;                                                                                          // 仅在上传中或查询进度中才能暂停
    m_state = Paused;                                                                                    // 状态置暂停
    m_tick.stop();                                                                                       // 停进度定时器
    m_retryTimer.stop();                                                                                 // 停重试定时器
    abortReply();                                                                                        // 中止在途请求
    m_inflightSent = 0;                                                                                  // 清零在途已发字节数
    m_attempt = 0;                                                                                       // 清零当前分片失败重试次数
    emit logMessage("已暂停上传（已确认完成的分片保留在服务端，点「继续」会重新查询进度并从断点续传）"); // 记录日志提示已暂停上传
    emit statusChanged("已暂停");                                                                        // 记录状态提示已暂停
    emit paused();                                                                                       // 发出暂停信号，通知界面
}

// 继续（仅 Paused 可调）：
//   状态回 Probing，清空上次响应，再发一次 GET /upload/status（firstTime=false）。
//   以服务端实际保留的区间为准重新计算缺口——暂停/断网期间服务端可能已保存部分片，
//   这样能避免重复传已落盘的分片；若是本地文件已关/无 hash 则失败提示重新选择文件。
void UploadTask::resume()
{
    if (m_state != Paused)
        return; // 仅在暂停状态下才能继续
    if (m_hash.isEmpty() || !m_file.isOpen())
    { // 如果哈希为空或文件未打开，说明没有可继续的上传任务
        emit failed("没有可继续的上传任务，请重新选择本地文件");
        return;
    }
    m_state = Probing;                                      // 状态回查询进度中
    m_lastResponse.clear();                                 // 清空上次响应
    emit logMessage("继续上传：正在重新查询服务端断点..."); // 记录日志提示继续上传
    emit statusChanged("正在查询服务端断点...");            // 记录状态提示继续上传
    requestStatus(false);                                   // 发一次 GET /upload/status（firstTime=false）
}
// 取消上传：
//   停定时器、abort 在途请求、关本地文件、清区间与缓存；
//   另发 GET /upload/abort?hash=xxx 让服务端删除该文件的 .part/.meta/.ranges（对齐网页取消上传），
//   这个清理请求异步执行，失败只记日志不影响界面复位；最后 emit canceled。
void UploadTask::cancel()
{
    if (m_state == Idle)
        return;          // 已经是空闲状态，不需要处理取消
    m_state = Canceling; // 状态置取消中，避免重复触发取消处理
    clearRunState();     // 清理运行状态：停定时器、中止请求、关文件、清缓存
    // 与服务端 /upload/abort 对齐：取消上传时清理该 hash 的 .part/.meta/.ranges
    if (!m_hash.isEmpty() && !m_baseUrl.isEmpty())
    {
        QNetworkRequest req = makeHttpRequest(QUrl(m_baseUrl + "/upload/abort?hash=" + enc(m_hash)));  // 构建取消上传请求 URL
        QNetworkReply *r = m_manager.get(req);                                                         // 发送 GET 请求
        connect(r, &QNetworkReply::finished, this, [this, r]() {                                       // 取消上传请求完成后的回调
            if (r->error() != QNetworkReply::NoError)                                                  // 如果请求失败
                emit logMessage("清理服务端断点失败：" + r->errorString() + "（不影响后续重新上传）"); // 记录日志提示清理失败，但不影响后续重新上传
            else
                emit logMessage("已清理服务端该文件的断点（" + m_hash + "）"); // 记录日志提示已清理断点
            r->deleteLater();                                                  // 延迟删除请求对象，避免立即销毁导致潜在问题
        });
    }
    emit logMessage("已取消上传"); // 记录日志提示已取消上传
    emit statusChanged("已取消");  // 记录状态提示已取消
    emit canceled();               // 发出取消信号，通知界面
}
// 成功收尾：停定时器、关本地文件、m_done=m_total；
// emit 最终 100% 进度、完成日志（提示文件在服务端 filedir/<文件名>）、状态/finished。
void UploadTask::finishSuccess()
{
    m_tick.stop();       // 停定时器
    m_retryTimer.stop(); // 停定时器
    m_state = Idle;      // 状态置空闲
    if (m_file.isOpen())
        m_file.close();                  // 关闭文件
    m_done = m_total;                    // 已确认字节数置为总大小
    m_inflightSent = 0;                  // 在途已发字节数置为 0
    emit progress(m_done, m_total, 0.0); // 发最终进度
    emit logMessage(QString("上传完成：%1（%2 字节）已保存到服务端 filedir/%1")
                        .arg(m_fileName)
                        .arg(m_total)); // 记录上传完成日志
    emit statusChanged("上传完成");     // 记录上传完成状态
    emit finished(m_fileName, m_total); // 发出完成信号，通知界面
}
// 失败收尾：停定时器、abort 在途请求、关本地文件、清区间缓存，状态回 Idle；
// 注意：**不调用 /upload/abort**，服务端已确认的分片保留，用户重新点开始同一文件可续传；
// 记录失败日志/状态并 emit failed(why)。
void UploadTask::fail(const QString &why)
{
    if (m_state == Idle)
        return;                          // 已经是空闲状态，不需要处理失败
    m_state = Canceling;                 // 状态置取消中，避免重复触发失败处理
    clearRunState();                     // 清理运行状态：停定时器、中止请求、关文件、清缓存
    emit logMessage("上传失败：" + why); // 记录失败日志
    emit statusChanged("失败：" + why);  // 记录失败状态
    emit failed(why);                    // 发出失败信号，通知界面
}
// 200ms 定时统计：cur = min(total, 已确认 m_done + 当前在途已发 m_inflightSent)；
// 用两次 tick 之间 cur 的增量 / 时间差算 MB/s（1MB=1024*1024），clamp 后 emit progress。
// 这样即使在 4MB 大分片发送途中，界面也能每 200ms 更新已上传 MB 与速度。
void UploadTask::onTick()
{
    if (m_state != Uploading)
        return;                                          // 仅在上传中统计进度
    qint64 cur = qMin(m_total, m_done + m_inflightSent); // 当前已上传字节数
    double mbps = m_speed.update(cur);                   // 更新速度计，计算当前速度（MB/s）
    emit progress(cur, m_total, mbps);                   // 发出进度信号，
}