// ============================================================================
// 文件：mainwindow.h
// 作用：主窗口（两个页签：下载 / 上传（断点续传）），只做界面展示与事件转发：
//   - 真正的网络/文件逻辑在 DownloadTask / UploadTask 中；
//   - 本类把按钮点击转成任务调用，再把任务信号（进度/状态/日志/完成/失败）
//     映射到 QTabWidget 里的进度条、标签与日志区。
// ============================================================================
#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <QNetworkAccessManager>
#include <QString>
#include <functional>

class QLabel;
class QPlainTextEdit;
class QProgressBar;
class DownloadTask;
class UploadTask;

QT_BEGIN_NAMESPACE
namespace Ui {
class MainWindow;
}
QT_END_NAMESPACE

// ----------------------------------------------------------------------------
// 主窗口类：构造时绑定所有控件和任务信号，析构时释放 ui
// ----------------------------------------------------------------------------
class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    explicit MainWindow(QWidget *parent = nullptr); // 构造：setupUi、创建两个任务、连接信号、初始化界面
    ~MainWindow() override;                         // 析构：delete ui

private slots:
    // ------------------------------ 下载页签 ------------------------------
    void onBrowse();                                   // 浏览下载保存路径
    void onStart();                                    // 开始下载（校验输入 → DownloadTask::start）
    void onResume();                                   // 继续下载（恢复暂停的分段）
    void onUrlChanged(const QString &text);            // 链接变化 → 自动建议保存文件名
    void onMetaReady(qint64 total, bool rangeSupported,
                     const QString &resolvedUrl, const QString &suggestedName); // 探测结果
    void onProgress(qint64 done, qint64 total, double mbPerSec); // 进度 / 已下载 MB / 速度
    void onFinished(const QString &path);              // 下载完成
    void onFailed(const QString &err);                 // 下载失败
    void onPaused();                                   // 下载已暂停
    void onCanceled();                                 // 下载已取消

    // ------------------------------ 上传页签 ------------------------------
    void onUploadBrowse();                             // 选择要上传的本地文件
    void onUploadStart();                              // 开始上传（固定 1MB/片、重试 3 次）
    void onUploadResume();                             // 继续上传（重查服务端断点后续传）
    void onUploadMeta(const QString &hash, const QString &fileName,
                      qint64 total, qint64 existingBytes); // 服务端已收断点信息
    void onUploadProgress(qint64 done, qint64 total, double mbPerSec); // 已传 MB / 速度
    void onUploadFinished(const QString &fileName, qint64 total); // 上传完成
    void onUploadFailed(const QString &err);           // 上传失败
    void onUploadPaused();                             // 上传已暂停
    void onUploadCanceled();                           // 上传已取消

private:
    // 下载/上传共用辅助：向指定日志区追加带时间戳的一行
    void appendLog(QPlainTextEdit *edit, const QString &text);
    // 下载/上传共用辅助：刷新进度条百分比 + “前缀：done / total” + 速度 MB/s 与 Mbps
    void updateTransferProgress(QProgressBar *bar, QLabel *sizeLabel, QLabel *speedLabel,
                                qint64 done, qint64 total, double mbPerSec, const QString &prefix);
    // 下载/上传共用辅助：把进度条与速度复位为初始状态（取消时用）
    void resetTransferProgress(QProgressBar *bar, QLabel *speedLabel);
    // 下载/上传共用辅助：完成时进度条 100%、大小 total/total、速度“完成”
    void finishTransferProgress(QProgressBar *bar, QLabel *sizeLabel, QLabel *speedLabel,
                                qint64 total, const QString &prefix, bool allowUnknown, bool suffix100);
    void setRunningUi(bool running);                   // 切换下载页控件可用状态
    void setUploadRunningUi(bool running);             // 切换上传页控件可用状态
    void suggestSavePath(const QString &urlText, bool force); // 根据 URL 推导保存路径
    static QString originOfUrl(const QString &urlText);        // 取 scheme://host[:port]
    // 有账号时先 POST /login 拿 sessionid Cookie，成功后再执行 onOk；失败只写日志与状态
    void loginThen(const QString &origin, QPlainTextEdit *log, QLabel *status, const std::function<void()> &onOk);
    static QString humanSize(qint64 bytes);            // 字节数转 B/KB/MB/GB 字符串

    Ui::MainWindow *ui;                 // Qt Designer 生成的界面指针
    DownloadTask *m_task = nullptr;     // 下载任务（父对象为 this）
    UploadTask *m_upload = nullptr;     // 上传任务（父对象为 this）
    bool m_autoSave = true;             // true=保存路径随链接自动建议；手动改过后不再覆盖
    qint64 m_total = -1;                // 最近一次下载总大小（-1 未知）
    qint64 m_uploadTotal = -1;          // 最近一次上传文件总大小
    QNetworkAccessManager *m_auth = nullptr; // 专门发登录请求，手动处理 302 与 Set-Cookie
    QString m_authCookie;               // 登录成功后的 sessionid=xxx
};

#endif // MAINWINDOW_H
