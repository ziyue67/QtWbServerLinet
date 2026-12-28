// ============================================================================
// 文件：main_cli.cpp
// 作用：无界面命令行版（与 GUI 共用 DownloadTask / UploadTask，用来做脚本验证和排错）：
//   下载：QtWbServerLinetCLI.exe <url> <输出文件> [线程数=4]
//   上传：QtWbServerLinetCLI.exe --upload <服务器地址> <本地文件> [分片字节=4MB] [重试=3]
// 输出：日志行 [log]/[meta]/[完成]/[失败] + 进度/速度行（回车刷新，MB/s 与 Mbps）。
// ============================================================================
#include "downloadtask.h"
#include "uploadtask.h"

#include "httputil.h"

#include <QCoreApplication>
#include <QTimer>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrl>
#include <cstdio>

// 同步登录：POST <origin>/login，手动处理 302 读取 Set-Cookie 里的 sessionid。
// 成功返回 "sessionid=xxxx"；未填用户名返回空串（不登录）；失败返回空串并打印原因。
static QByteArray loginForCookie(const QString &origin, const QString &user, const QString &pass, bool *failed)
{
    if (failed)
        *failed = false;
    if (user.isEmpty() || origin.isEmpty())
        return QByteArray();
    QNetworkAccessManager nam;
    QNetworkRequest req = makeHttpRequest(QUrl(origin + "/login"));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QLatin1String("application/x-www-form-urlencoded"));
    QByteArray body = "username=" + QUrl::toPercentEncoding(user) + "&password=" + QUrl::toPercentEncoding(pass);
    QNetworkReply *r = nam.post(req, body);
    QEventLoop loop;
    QObject::connect(r, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    const QByteArray sc = r->rawHeader("Set-Cookie");
    r->deleteLater();
    const int pos = sc.indexOf("sessionid=");
    if (pos < 0)
    {
        fprintf(stderr, "[登录失败] 用户名或密码错误（请先在网页端注册账号）\n");
        if (failed)
            *failed = true;
        return QByteArray();
    }
    const int end = sc.indexOf(';', pos);
    const QByteArray pair = (end > 0) ? sc.mid(pos, end - pos) : sc.mid(pos);
    fprintf(stderr, "[登录] %s 登录成功\n", user.toUtf8().constData());
    return pair;
}

static QString originOf(const QString &urlText)
{
    QUrl u(urlText.trimmed());
    if (!u.isValid() || u.host().isEmpty())
        return QString();
    QString o = u.scheme() + "://" + u.host();
    if (u.port() != -1)
        o += ":" + QString::number(u.port());
    return o;
}

// 打印两种模式的用法说明（参数不足时调用，退出码 2）。
static void printUsage(const char *prog)
{
    fprintf(stderr,
            "用法：\n"
            "  下载：%s <url> <输出文件> [线程数=4] [用户名] [密码]\n"
            "  上传：%s --upload <服务器地址(如 http://192.168.137.227:10086)> <本地文件> [分片字节=4194304] [重试次数=3] [用户名] [密码]\n"
            "  说明：填写用户名密码时先 POST <origin>/login 获取 sessionid，再随请求发送 Cookie。\n",
            prog, prog);
}

// 入口：
//   - argc<3 打印用法返回 2；
//   - argv[1]=="--upload" 走上传模式（UploadTask）；否则按“下载模式”处理（DownloadTask）；
//   - 通过 lambda 把任务信号转到 stdout：日志 [log]/[meta]、进度（\r 刷新）、[完成]/[失败]；
//   - finished → 退出码 0；failed 或 start() 同步失败 → 退出码 1。
int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    if (argc < 3)
    {
        printUsage(argv[0]);
        return 2;
    }

    const QString mode = QString::fromLocal8Bit(argv[1]);

    // ================= 上传模式（--upload） =================
    // 参数：server=argv[2]；file=argv[3]；chunk=argv[4]（默认 4MB）；retries=argv[5]（默认 3）
    // 进度行：上传 百分比、已传/总字节、当前速度 MB/s 与 Mbps；结束时打印平均速度。
    if (mode == "--upload")
    {
        if (argc < 4)
        {
            printUsage(argv[0]);
            return 2;
        }
        QString server = QString::fromLocal8Bit(argv[2]);
        QString file = QString::fromLocal8Bit(argv[3]);
        qint64 chunk = (argc >= 5) ? atoll(argv[4]) : 4 * 1024 * 1024;
        int retries = (argc >= 6) ? atoi(argv[5]) : 3;
        QString user = (argc >= 7) ? QString::fromLocal8Bit(argv[6]) : QString();
        QString pass = (argc >= 8) ? QString::fromLocal8Bit(argv[7]) : QString();
        bool loginFailed = false;
        QByteArray cookie = loginForCookie(originOf(server), user, pass, &loginFailed);
        if (loginFailed)
            return 1;

        UploadTask task;
        task.setAuthCookie(cookie);
        QElapsedTimer timer;
        timer.start();
        qint64 lastDone = 0;

        QObject::connect(&task, &UploadTask::logMessage, [](const QString &s) {
            printf("[log] %s\n", s.toUtf8().constData());
            fflush(stdout);
        });
        QObject::connect(&task, &UploadTask::metaReady, [&](const QString &hash, const QString &name, qint64 total, qint64 existing) {
            printf("[meta] hash=%s name=%s total=%lld existing=%lld\n",
                   hash.toUtf8().constData(), name.toUtf8().constData(), (long long)total, (long long)existing);
            fflush(stdout);
        });
        QObject::connect(&task, &UploadTask::progress, [&](qint64 done, qint64 total, double mbps) {
            lastDone = done;
            printf("\r上传 %5.1f%%  %lld/%lld bytes  %.2f MB/s (%.1f Mbps)   ",
                   total > 0 ? double(done) * 100.0 / double(total) : 0.0,
                   (long long)done, (long long)total, mbps, mbps * 8.0);
            fflush(stdout);
        });
        QObject::connect(&task, &UploadTask::finished, [&](const QString &name, qint64 total) {
            double sec = timer.elapsed() / 1000.0;
            double mb = double(total) / 1048576.0;
            printf("\n[完成] %s  %lld bytes  elapsed=%.2fs  avg=%.2f MB/s (%.1f Mbps)\n",
                   name.toUtf8().constData(), (long long)total, sec, mb / (sec + 1e-9), mb / (sec + 1e-9) * 8.0);
            fflush(stdout);
            QCoreApplication::exit(0);
        });
        QObject::connect(&task, &UploadTask::failed, [&](const QString &err) {
            printf("\n[失败] %s\n", err.toUtf8().constData());
            fflush(stdout);
            QCoreApplication::exit(1);
        });

        task.start(QUrl(server), file, chunk, retries);
        if (!task.isBusy())
            QTimer::singleShot(200, []() { QCoreApplication::exit(1); });
        return app.exec();
    }

    // ================= 下载模式 =================
    // ================= 下载模式（默认） =================
    // 参数：url=argv[1]；out=argv[2]；threads=argv[3]（默认 4）
    // 进度行：百分比、已下载/总字节、速度 MB/s 与 Mbps；结束时打印平均速度。
    QString url = QString::fromLocal8Bit(argv[1]);
    QString out = QString::fromLocal8Bit(argv[2]);
    int threads = (argc >= 4) ? atoi(argv[3]) : 4;
    QString user = (argc >= 5) ? QString::fromLocal8Bit(argv[4]) : QString();
    QString pass = (argc >= 6) ? QString::fromLocal8Bit(argv[5]) : QString();
    bool loginFailed = false;
    QByteArray cookie = loginForCookie(originOf(url), user, pass, &loginFailed);
    if (loginFailed)
        return 1;

    DownloadTask task;
    task.setAuthCookie(cookie);
    QElapsedTimer timer;
    timer.start();
    qint64 shown = 0;

    QObject::connect(&task, &DownloadTask::logMessage, [](const QString &s) {
        printf("[log] %s\n", s.toUtf8().constData());
        fflush(stdout);
    });
    QObject::connect(&task, &DownloadTask::metaReady, [&](qint64 total, bool range, const QString &resolved, const QString &name) {
        printf("[meta] total=%lld range=%s resolved=%s name=%s\n", (long long)total, range ? "yes" : "no",
               resolved.toUtf8().constData(), name.toUtf8().constData());
        fflush(stdout);
    });
    QObject::connect(&task, &DownloadTask::progress, [&](qint64 done, qint64 total, double mbps) {
        if (total > 0)
            printf("\r进度 %5.1f%%  %lld/%lld bytes  %.2f MB/s (%.1f Mbps)   ",
                   double(done) * 100.0 / double(total), (long long)done, (long long)total, mbps, mbps * 8.0);
        else
            printf("\r已下载 %lld bytes  %.2f MB/s (%.1f Mbps)   ", (long long)done, mbps, mbps * 8.0);
        fflush(stdout);
        shown = done;
    });
    QObject::connect(&task, &DownloadTask::finished, [&](const QString &path) {
        qint64 bytes = task.doneBytes();
        if (bytes <= 0)
            bytes = shown;
        printf("\n[完成] %s  size=%lld  elapsed=%.2fs  avg=%.2f MB/s (%.1f Mbps)\n",
               path.toUtf8().constData(), (long long)bytes, timer.elapsed() / 1000.0,
               (double(bytes) / 1048576.0) / (timer.elapsed() / 1000.0 + 1e-9),
               (double(bytes) / 1048576.0) / (timer.elapsed() / 1000.0 + 1e-9) * 8.0);
        fflush(stdout);
        QCoreApplication::exit(0);
    });
    QObject::connect(&task, &DownloadTask::failed, [&](const QString &err) {
        printf("\n[失败] %s\n", err.toUtf8().constData());
        fflush(stdout);
        QCoreApplication::exit(1);
    });

    task.start(QUrl(url), out, threads);
    if (!task.isBusy())
        QTimer::singleShot(200, []() { QCoreApplication::exit(1); });
    return app.exec();
}
