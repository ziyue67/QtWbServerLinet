// ============================================================================
// 文件：downloadtask.h
// 作用：单文件下载任务（下载页签的后端核心），纯 Qt Network，不阻塞界面。
//
// 工作流程：
//   1) 探测：GET Range: bytes=0-0，看服务器是否回 206 以及 Content-Range 总长；
//   2) 支持 Range：把 [0, total-1] 均分成 N 段，N 个独立 GET（各带 Range）并行写同一 .part；
//      不支持 Range：退回单连接 GET 200 整份下载；
//   3) 全部写完才把 <保存路径>.part 改名为目标文件；暂停/取消/失败时按需保留或删 .part；
//   4) 定时器每 200ms 用两次字节差算速度，progress 信号携带 MB/s。
//
// 线程模型：所有网络/文件操作都在主线程事件循环里（Qt 异步信号），不存在跨线程竞争。
// ============================================================================
#ifndef DOWNLOADTASK_H
#define DOWNLOADTASK_H

#include <QObject>
#include <QUrl>
#include <QString>
#include <QFile>
#include <QTimer>
#include "httputil.h"
#include <QNetworkAccessManager>
#include <QVector>

class QNetworkReply;

// 单文件下载任务：先探测 Range/大小，再按线程数分段并发下载（服务器不支持 Range 时退回单流）
// ----------------------------------------------------------------------------
// DownloadTask：一次下载任务的完整生命周期（探测 → 下载 → 暂停/继续 → 完成/失败/取消）
// 通过信号与界面通信，界面只需要连接信号 + 调用公有槽方法。
// ----------------------------------------------------------------------------
class DownloadTask : public QObject
{
    Q_OBJECT
public:
    // 构造函数：建立 200ms 进度/速度定时器
    explicit DownloadTask(QObject *parent = nullptr);
    // 析构：中止所有请求并关闭本地文件
    ~DownloadTask() override;

    // 开始一次新下载：url 支持 http/https 与重定向；savePath 为最终保存路径；threads 为分段连接数(1~16)
    void start(const QUrl &url, const QString &savePath, int threads);
    // 暂停：中止各连接但保留 worker 当前偏移，之后可 resume 断点续传（仅 Range 模式）
    void pause();
    // 继续：从各 worker 的 pos 重新发 Range 请求；不支持 Range 时从头下载
    void resume();
    // 取消：停止所有连接、删除 .part 临时文件并回到空闲
    void cancel();

    // 是否正在探测或下载中（界面据此禁用输入/切换按钮）
    bool isBusy() const { return m_state == Probing || m_state == Downloading; }
    // 文件总字节数（-1 表示未知）
    qint64 totalBytes() const { return m_total; }
    // 当前已写入 .part 的字节数
    qint64 doneBytes() const { return m_done; }
    // 最终保存路径（绝对路径）
    QString savePath() const { return m_savePath; }
    // 设置登录后拿到的会话 Cookie（形如 "sessionid=xxxx"），探测与分段请求自动携带
    void setAuthCookie(const QByteArray &cookie) { m_cookie = cookie; }

// ------------------------------ 对外信号 ------------------------------
signals:
    // 探测完成：总大小、是否支持分段、重定向后的真实地址、服务器建议文件名
    void metaReady(qint64 total, bool rangeSupported, const QString &resolvedUrl, const QString &suggestedName);
    // 进度/速度：已下载 done / total 字节；mbPerSec 为 MB/s（×8 即 Mbps）
    void progress(qint64 done, qint64 total, double mbPerSec);
    // 状态文字（界面显示在“状态：”标签）
    void statusChanged(const QString &text);
    // 需要追加到日志区的明细
    void logMessage(const QString &text);
    // 下载成功（.part 已改名为最终文件），参数为最终路径
    void finished(const QString &path);
    // 下载失败，参数为中文原因
    void failed(const QString &error);
    // 已暂停
    void paused();
    // 已取消
    void canceled();

// ------------------------------ 内部槽 ------------------------------
private slots:
    // 探测请求结束：解析响应头并决定分段/单流
    void onProbeFinished();
    // 速度定时器：每 200ms 统计一次并 emit progress
    void onTick();

// ------------------------------ 内部实现 ------------------------------
private:
    // 一个下载连接的上下文：负责闭区间 [start, end]，pos 是下一个要 pwrite 的偏移
        // （注意：这里用 QFile::seek+write 写到指定偏移，效果等价参考实现的 pwrite）
    struct Worker
    {
        qint64 start = 0;
        qint64 end = -1; // 闭区间
        qint64 pos = 0;  // 下一个要写的偏移
        QNetworkReply *reply = nullptr;
    };

    // 状态机：空闲 / 探测中 / 下载中 / 已暂停 / 正在取消 / 收尾合并
    enum State { Idle, Probing, Downloading, Paused, Canceling, Finishing };

    // 发探测请求（Range: bytes=0-0），拿响应头
    void startProbe();
    // （保留声明，当前实现在 onProbeFinished 中统一处理）
    void onProbeMeta();
    // 根据探测结果创建 .part、切分各 worker 并启动下载
    void beginDownload();
    // 给第 index 个 worker 发起带 Range 的 GET
    void startWorker(int index);
    // 某连接有数据可读：写入对应偏移
    void onWorkerReadyRead(int index);
    // 某连接结束：校验是否收满本段
    void onWorkerFinished(int index);
    // 把数据截断到本段剩余长度并写入 .part 对应偏移
    void writeData(int index, QByteArray &data);
    // 所有 worker 完成 → 原子改名成目标文件
    void checkAllDone();
    // 收尾（当前合并在 checkAllDone 里直接完成）
    void finishSuccess();
    // 统一失败出口：清理并 emit failed
    void fail(const QString &why);
    // 中止探测/所有 worker 请求（幂等）
    void abortAllReplies();
    // 重置全部任务状态，便于连续开始新任务
    void resetForNewTask();
    // 从 Content-Disposition 或 URL 推导保存文件名
    QString suggestNameFromHeaders(const QString &disp, const QUrl &url) const;
    // 中止连接、关文件、按需删 .part、清 worker 并复位为 Idle（取消/失败共用）
    void cleanupAndStop(bool removePart);

    // 网络管理器：探测与各 worker 共用
    QNetworkAccessManager m_manager;
    // 登录会话 Cookie（空表示未登录，仅能访问公开链接）
    QByteArray m_cookie;
    // 200ms 进度/速度定时器
    QTimer m_tick;
    // 速度统计器（时间+字节差 → MB/s，与上传任务共用）
    SpeedMeter m_speed;
    // 当前状态
    State m_state = Idle;

    // 用户输入的原始地址
    QUrl m_url;        // 用户输入的原始地址
    // 跟随重定向后的真实地址（后续分段请求都发这里）
    QUrl m_finalUrl;   // 跟随重定向后的真实地址
    // 目标文件绝对路径
    QString m_savePath;
    // 临时文件绝对路径 = m_savePath + ".part"
    QString m_partPath;
    // 临时文件句柄（写模式）
    QFile m_file;

    // 分段线程数（1~16）
    int m_threads = 4;
    // 探测结果：服务器是否支持 Range 分段
    bool m_rangeSupported = false;
    // 文件总字节数（-1=未知，单流下载时可能未知）
    qint64 m_total = -1;
    // 已写入总字节数
    qint64 m_done = 0;

    // 探测请求对象
    QNetworkReply *m_probeReply = nullptr;
    // 是否已从响应头抓取到探测所需信息
    bool m_probeCaptured = false;
    // 探测响应的 HTTP 状态码
    int m_probeStatus = 0;
    // 探测响应头 Content-Range 原串（如 bytes 0-0/12345）
    QString m_probeContentRange;
    // 探测响应头 Content-Length
    QString m_probeContentLength;
    // 探测响应头 Accept-Ranges（当前仅记录）
    QString m_probeAcceptRanges;
    // 探测响应头 Content-Disposition（用于文件名）
    QString m_probeContentDisp;
    // 探测后最终 URL（重定向后）
    QUrl m_probeFinalUrl;

    // 所有分段下载 worker
    QVector<Worker> m_workers;
    // 已完成的 worker 数量
    int m_finishedWorkers = 0;
};

#endif // DOWNLOADTASK_H
