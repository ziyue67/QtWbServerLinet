// ============================================================================
// 文件：uploadtask.h
// 作用：断点续传上传任务（上传页签的后端核心），协议/标识完全对齐服务端：
//   - 标识 hash：FNV-1a 64（文件名 UTF-8 + "-大小-" + 首/中/尾各最多 1MB 内容抽样）
//   - GET  /upload/status?hash=xxx        → 已收区间纯文本，如 "0-1048575,2097152-3145727"
//   - POST /upload?hash=&name=&total=&start= （Content-Type: application/octet-stream，body 为该片原始字节）
//   - GET  /upload/abort?hash=xxx         → 取消上传时清理服务端 .part/.meta/.ranges
//
// 服务端落地：暂存于 <服务端工作目录>/filedir/.upload/<hash>.part/.meta/.ranges，
// 所有区间收齐且 .part 大小等于 total 后服务端自动合并到 filedir/<原文件名>。
// 客户端本地的原文件只读不改；暂停/关闭程序后服务端断点保留，选同一文件可续传。
// ============================================================================
#ifndef UPLOADTASK_H
#define UPLOADTASK_H

#include <QObject>
#include <QUrl>
#include <QString>
#include <QFile>
#include <QByteArray>
#include <QTimer>
#include "httputil.h"
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QVector>

// 断点续传上传任务：完全对齐服务端 UploadManager 协议
//   标识：FNV-1a 64（文件名 + "-大小-" + 首/中/尾各最多 1MB 抽样）
//   GET  /upload/status?hash=xxx                      查已收区间
//   POST /upload?hash=&name=&total=&start=            Content-Type: application/octet-stream 发一片原始字节
//   GET  /upload/abort?hash=xxx                       取消时清理服务端断点
// ----------------------------------------------------------------------------
// UploadTask：管理一次上传任务（计算 hash → 查断点 → 逐片 POST → 重试/暂停/继续/取消）
// ----------------------------------------------------------------------------
class UploadTask : public QObject
{
    Q_OBJECT
public:
    // 构造函数：建立 200ms 速度定时器与失败重试定时器
    explicit UploadTask(QObject *parent = nullptr);
    // 析构：停定时器、中止在途请求、关闭本地文件（不清理服务端断点）
    ~UploadTask() override;

    // 开始上传：serverAddress 形如 http://ip:port（只用 scheme/host/port）；
    // localFile 本地文件路径；chunkSize 分片字节（64KB~16MB，界面固定 1MB）；retries 失败重试次数(0~10，界面固定 3)
    void start(const QUrl &serverAddress, const QString &localFile, qint64 chunkSize, int retries);
    // 暂停：中止当前在途分片（该片未落盘），保留已完成分片；继续时重新查服务端进度
    void pause();
    // 继续：从暂停态重新 GET /upload/status，按服务端实际区间算缺口继续传
    void resume();
    // 取消：停任务并调用 /upload/abort 清掉服务端该 hash 的断点三件套
    void cancel();

    // 是否在探测（查进度/hash）或上传中
    bool isBusy() const { return m_state == Probing || m_state == Uploading; }
    // 是否已暂停（可调用 resume）
    bool isPaused() const { return m_state == Paused; }
    // 当前本地文件算出的 16 位十六进制标识
    QString hash() const { return m_hash; }
    // 本地文件名（服务端最终文件名）
    QString fileName() const { return m_fileName; }
    // 本地文件字节数
    qint64 fileSize() const { return m_total; }
    // 设置登录后拿到的会话 Cookie（形如 "sessionid=xxxx"），进度查询/分片/取消请求自动携带
    void setAuthCookie(const QByteArray &cookie) { m_cookie = cookie; }

// ------------------------------ 对外信号 ------------------------------
signals:
    // 拿到服务端进度后发出：hash、文件名、总大小、服务端已收字节数
    void metaReady(const QString &hash, const QString &fileName, qint64 total, qint64 existingBytes);
    // 进度/速度：done 为已确认字节 + 在途已发字节（≤total）；mbPerSec 为 MB/s
    void progress(qint64 done, qint64 total, double mbPerSec);
    // 状态文字（界面显示在“状态：”标签）
    void statusChanged(const QString &text);
    // 日志明细（写上传日志区）
    void logMessage(const QString &text);
    // 上传成功：服务端已合并文件并返回“上传完成”
    void finished(const QString &fileName, qint64 total);
    // 上传失败：中文原因（服务端断点仍保留，可重新开始续传）
    void failed(const QString &error);
    // 已暂停
    void paused();
    // 已取消
    void canceled();

// ------------------------------ 内部槽 ------------------------------
private slots:
    // 200ms 速度/进度统计定时器
    void onTick();

// ------------------------------ 内部实现 ------------------------------
private:
    // 已收到/缺失的闭区间 [start, end]
    struct Range
    {
        qint64 start = 0;
        qint64 end = 0;
    };
    // 状态机：空闲 / 查询进度中 / 上传中 / 已暂停 / 正在取消
    enum State { Idle, Probing, Uploading, Paused, Canceling };
    // 在途请求类型：无 / 查进度(GET) / 发分片(POST)
    enum RequestKind { NoRequest, StatusRequest, ChunkRequest };

    // 中止并释放当前在途请求（断开信号防回调重入）
    void abortReply();
    // 停止定时器/中止请求/关文件/清运行缓存并回 Idle（取消/失败共用）
    void clearRunState();
    // 跳过已覆盖缺口并把 m_pos 对齐到下一缺口起点，返回是否仍有缺口
    bool advanceGap();
    // 清空一次任务的所有临时状态（请求、文件、区间队列、缓存）
    void resetTransient();
    // 计算服务端同款文件标识（FNV-1a 64 + 首/中/尾抽样）
    QString computeHash(QFile &file, const QString &name, qint64 size, bool &ok) const;
    // 发起 GET /upload/status?hash=... 查询服务端已收区间
    bool requestStatus(bool firstTime);
    // 从下一个缺失区间取一片并 POST /upload
    void uploadNextChunk();
    // 所有 GET/POST 的统一完成回调，按 m_reqKind 分派
    void onReplyFinished(QNetworkReply *reply);
    // 处理 /upload/status 响应：解析区间、算缺口、进入上传
    void handleStatus(int status, QNetworkReply::NetworkError err, const QString &errStr, const QString &text);
    // 处理分片 POST 响应：重试、推进进度、判断是否“上传完成”
    void handleChunk(int status, QNetworkReply::NetworkError err, const QString &errStr, const QString &text);
    // 上传成功收尾：关文件、发完成进度/日志/finished
    void finishSuccess();
    // 失败统一出口：清理本地请求与文件，保留服务端断点
    void fail(const QString &why);
    // 网络错误/HTTP 状态/服务端文本 → 中文可读原因与排查建议
    static QString friendlyError(int status, QNetworkReply::NetworkError err, const QString &errStr, const QString &body);
    // 解析 "0-99,200-299" 区间串并合并排序
    static QVector<Range> parseRanges(const QString &text);
    // 区间表总字节数
    static qint64 coveredBytes(const QVector<Range> &ranges);
    // 求 [0,total-1] 内的缺失区间列表
    static QVector<Range> missingGaps(const QVector<Range> &ranges, qint64 total);
    // 把 one 并入有序不重叠区间表（重叠/相邻合并）
    static void mergeInto(QVector<Range> &ranges, Range one);
    // 计算全文件 MD5（32 位小写十六进制），读取失败返回空串
    QString computeFullMd5(QFile &file, bool &ok) const;

    // 网络管理器
    QNetworkAccessManager m_manager;
    // 登录会话 Cookie（空表示未登录，服务端会拒绝分片上传）
    QByteArray m_cookie;
    // 200ms 进度/速度定时器
    QTimer m_tick;
    // 单次重试定时器（退避后重发当前分片）
    QTimer m_retryTimer;
    // 速度统计器（时间+字节差 → MB/s，与下载任务共用）
    SpeedMeter m_speed;
    // 当前状态
    State m_state = Idle;
    // 当前在途请求类型
    RequestKind m_reqKind = NoRequest;

    // 本地源文件（只读）
    QFile m_file;
    // 本地源文件绝对路径
    QString m_localPath;
    // 文件名（参与 hash，也是服务端保存名）
    QString m_fileName;
    // 文件标识（16 位十六进制）
    QString m_hash;
    // 全文件 MD5（32 位小写十六进制，可选交给服务端在合并前校验）
    QString m_md5;
    // 服务器根地址 scheme://host[:port]
    QString m_baseUrl;
    // 本地文件大小
    qint64 m_total = 0;
    // 分片大小，默认 1MB（参考 ul_client 默认）
    qint64 m_chunkSize = 1024 * 1024;
    // 每片失败重试次数，默认 3
    int m_retries = 3;
    // 当前片已重试次数
    int m_attempt = 0;

    // 当前在途的进度/分片请求
    QNetworkReply *m_reply = nullptr;
    // 当前分片数据（POST 期间保持存活）
    QByteArray m_chunkData;
    // 当前分片起始偏移
    qint64 m_chunkStart = 0;
    // 当前分片长度
    qint64 m_chunkLen = 0;
    // 当前在途分片已发出的字节（uploadProgress）
    qint64 m_inflightSent = 0;
    // 已确认上传的总字节（服务端已落盘 + 本次已完成片）
    qint64 m_done = 0;

    // 当前任务还缺的区间列表（升序）
    QVector<Range> m_missing;
    // 正在上传第几个缺失区间
    int m_gapIndex = 0;
    // 当前片在文件中的偏移
    qint64 m_pos = 0;
    // 区分首次探测/继续上传（只影响日志文案）
    bool m_firstStatus = true;
    // 最近一次分片响应文本（用来确认“上传完成”）
    QString m_lastResponse;
};

#endif // UPLOADTASK_H
