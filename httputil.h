// ============================================================================
// 文件：httputil.h
// 作用：下载任务与上传任务共用的小工具（纯头文件）：
//   1) makeHttpRequest()：统一 UA / Accept / 禁用压缩 / 重定向策略；
//   2) SpeedMeter：把“时间间隔 + 字节增量 -> MB/s”的计时逻辑封装起来，
//      避免 DownloadTask / UploadTask 各自维护一套 m_lastBytes/m_speedTimer。
// ============================================================================
#ifndef HTTPUTIL_H
#define HTTPUTIL_H

#include <QNetworkRequest> // 提供 QNetworkRequest（封装一次 HTTP 请求的 URL、请求头、属性）
#include <QUrl>            // 提供 QUrl（统一表示 URL，负责编码/解析）
#include <QElapsedTimer>   // 提供 QElapsedTimer（高精度、单调递增的计时器，不受系统时间调整影响）
#include <QByteArray>      // 提供 QByteArray（这里用于 setRawHeader 的字节数组参数）

// 构造公共 HTTP 请求：模拟浏览器 UA、接受任意内容、禁用传输压缩（保证 Range 字节与文件一致），
// 并启用安全重定向跟随（301/302/303/307/308 自动跳转）。下载探测/分段与上传分片都复用它。
inline QNetworkRequest makeHttpRequest(const QUrl &url)
{
    // 模拟浏览器的 User-Agent；末尾附带本程序标识，便于服务端/排错识别来源。
    static const char kUA[] = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) HttpDownloadTester/1.0";
    QNetworkRequest req(url);                        // 用目标 URL 初始化请求对象
    req.setRawHeader("User-Agent", kUA);             // 设置 UA（原样设置，不做额外转义）
    req.setRawHeader("Accept", "*/*");               // 表示可接受任意类型的内容
    req.setRawHeader("Accept-Encoding", "identity"); // 明确要求不做内容压缩，保证字节语义一致
    // 设置重定向策略：安全跟随重定向（如 302 跳转），避免重定向到更不安全的地址。
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    return req; // 返回配置完成的请求对象
}

// 带会话 Cookie 的重载：服务端要求登录后才能下载/上传，Cookie 形如 "sessionid=xxxx"
inline QNetworkRequest makeHttpRequest(const QUrl &url, const QByteArray &cookie)
{
    QNetworkRequest req = makeHttpRequest(url);
    if (!cookie.isEmpty())
        req.setRawHeader("Cookie", cookie);
    return req;
}

// 速度统计器：记录上次字节数与时间；每次 update(累计字节) 返回该区间速度（MB/s，1MB=1024*1024）。
// 下载 onTick 用 m_done，上传 onTick 用 min(total, m_done + 在途已发字节)。
class SpeedMeter
{
public:
    // 重置起点（开始下载 / 继续下载 / 上传开始或恢复时调用）
    // 参数 bytes：重置时刻的“已累计字节数”，作为后续差值计算的基准。
    // 同时把上次速度清零并重启计时器，保证第一次 update 计算的是新区间。
    void reset(qint64 bytes)
    {
        m_lastBytes = bytes; // 记录基准字节数
        m_lastMbps = 0.0;    // 清零上次速度
        m_timer.restart();   // 重启计时器（重新开始计区间时间）
    }

    // 传入当前累计字节数，返回距上次调用这段时间的平均速度（MB/s）；
    // 首次/异常（间隔<=0）返回 0，避免除零。
    // 参数 bytes：当前累计字节数（应单调不减；若发生回退，delta 可能为负，此处不做钳制）。
    // 返回值：本区间的平均速度，单位 MB/s（1MB = 1024*1024 字节）。
    double update(qint64 bytes)
    {
        qint64 ms = m_timer.restart();      // 取上次到现在的毫秒数，并同时重置计时起点
        qint64 delta = bytes - m_lastBytes; // 本区间新增字节数
        m_lastBytes = bytes;                // 更新基准字节数，供下次计算
        // 防止除零：仅当时间间隔 > 0 时计算速度；
        // 换算：(字节数 / 1MB) ÷ (毫秒数 / 1000) = MB/s。
        m_lastMbps = (ms > 0) ? (double(delta) / 1048576.0) / (double(ms) / 1000.0) : 0.0;
        return m_lastMbps; // 返回本次计算出的速度
    }

    // 最近一次 update 算出的速度（用于分片完成瞬间立即刷新界面）
    // 无副作用，仅读取缓存值。
    double lastMbps() const { return m_lastMbps; }

private:
    QElapsedTimer m_timer;   // 计时器：测量两次 update 之间的时间间隔（毫秒）
    qint64 m_lastBytes = 0;  // 上一次记录的累计字节数（用于求差值）
    double m_lastMbps = 0.0; // 上一次计算出的速度（MB/s），供 lastMbps() 读取
};

#endif // HTTPUTIL_H
