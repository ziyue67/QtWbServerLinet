// ============================================================================
// 文件：mainwindow.cpp
// 作用：MainWindow 实现 —— 界面事件与后台任务信号的桥接。
//   下载页：urlEdit/saveEdit/threadSpin/startBtn/pauseBtn/resumeBtn/cancelBtn/
//           progressBar/statusLabel/sizeLabel/speedLabel/logView
//   上传页：uploadServerEdit/uploadFileEdit/uploadBrowseBtn/uploadStartBtn/
//           uploadPauseBtn/uploadResumeBtn/uploadCancelBtn/uploadProgressBar/
//           uploadStatusLabel/uploadSizeLabel/uploadSpeedLabel/uploadLogView
//   业务逻辑（探测、分片、重试、hash、区间）在 DownloadTask / UploadTask 中。
// ============================================================================
#include "mainwindow.h"
#include "ui_mainwindow.h"
#include "downloadtask.h"
#include "uploadtask.h"

#include <QFileDialog>
#include <QStandardPaths>
#include <QDir>
#include <QFileInfo>
#include <QUrl>
#include <QDateTime>

// 构造：setupUi → 创建任务 → 连接所有按钮/任务信号 → 初始化控件状态。
MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent), ui(new Ui::MainWindow)
{
    ui->setupUi(this);
    m_task = new DownloadTask(this);
    m_upload = new UploadTask(this);

    // ---------- 下载 ----------
    connect(ui->browseBtn, &QPushButton::clicked, this, &MainWindow::onBrowse);
    connect(ui->startBtn, &QPushButton::clicked, this, &MainWindow::onStart);
    connect(ui->pauseBtn, &QPushButton::clicked, m_task, &DownloadTask::pause);
    connect(ui->resumeBtn, &QPushButton::clicked, this, &MainWindow::onResume);
    connect(ui->cancelBtn, &QPushButton::clicked, m_task, &DownloadTask::cancel);
    connect(ui->urlEdit, &QLineEdit::textChanged, this, &MainWindow::onUrlChanged);
    connect(ui->saveEdit, &QLineEdit::textEdited, this, [this]()
            { m_autoSave = false; });

    connect(m_task, &DownloadTask::metaReady, this, &MainWindow::onMetaReady);
    connect(m_task, &DownloadTask::progress, this, &MainWindow::onProgress);
    connect(m_task, &DownloadTask::statusChanged, this, [this](const QString &t)
            { ui->statusLabel->setText("状态：" + t); });
    connect(m_task, &DownloadTask::logMessage, this, [this](const QString &t)
            { appendLog(ui->logView, t); });
    connect(m_task, &DownloadTask::finished, this, &MainWindow::onFinished);
    connect(m_task, &DownloadTask::failed, this, &MainWindow::onFailed);
    connect(m_task, &DownloadTask::paused, this, &MainWindow::onPaused);
    connect(m_task, &DownloadTask::canceled, this, &MainWindow::onCanceled);

    // ---------- 上传 ----------
    connect(ui->uploadBrowseBtn, &QPushButton::clicked, this, &MainWindow::onUploadBrowse);
    connect(ui->uploadStartBtn, &QPushButton::clicked, this, &MainWindow::onUploadStart);
    connect(ui->uploadPauseBtn, &QPushButton::clicked, m_upload, &UploadTask::pause);
    connect(ui->uploadResumeBtn, &QPushButton::clicked, this, &MainWindow::onUploadResume);
    connect(ui->uploadCancelBtn, &QPushButton::clicked, m_upload, &UploadTask::cancel);

    connect(m_upload, &UploadTask::metaReady, this, &MainWindow::onUploadMeta);
    connect(m_upload, &UploadTask::progress, this, &MainWindow::onUploadProgress);
    connect(m_upload, &UploadTask::statusChanged, this, [this](const QString &t)
            { ui->uploadStatusLabel->setText("状态：" + t); });
    connect(m_upload, &UploadTask::logMessage, this, [this](const QString &t)
            { appendLog(ui->uploadLogView, t); });
    connect(m_upload, &UploadTask::finished, this, &MainWindow::onUploadFinished);
    connect(m_upload, &UploadTask::failed, this, &MainWindow::onUploadFailed);
    connect(m_upload, &UploadTask::paused, this, &MainWindow::onUploadPaused);
    connect(m_upload, &UploadTask::canceled, this, &MainWindow::onUploadCanceled);

    m_autoSave = true;                          // 自动根据 URL 填充保存路径
    suggestSavePath(ui->urlEdit->text(), true); // 初始化保存路径
    setRunningUi(false);                        // 初始化下载页控件状态
    setUploadRunningUi(false);                  // 初始化上传页控件状态
}
// 析构：释放 ui（任务对象由 QObject 父子关系自动释放，会中止在途请求）。
MainWindow::~MainWindow()
{
    delete ui;
}
// 字节数格式化：按 1024 进位输出 B/KB/MB/GB（保留 2 位小数），用于“已下载/已传/总大小”展示。
QString MainWindow::humanSize(qint64 bytes)
{
    if (bytes < 0)
        return "未知";
    if (bytes >= 1024LL * 1024 * 1024)                                            // GB
        return QString::number(bytes / 1024.0 / 1024.0 / 1024.0, 'f', 2) + " GB"; // GB
    if (bytes >= 1024LL * 1024)                                                   // MB
        return QString::number(bytes / 1024.0 / 1024.0, 'f', 2) + " MB";
    if (bytes >= 1024LL) // KB
        return QString::number(bytes / 1024.0, 'f', 2) + " KB";
    return QString::number(bytes) + " B";
}
// 下载/上传共用：给指定日志区追加一行，前缀 [HH:mm:ss] 时间戳。
void MainWindow::appendLog(QPlainTextEdit *edit, const QString &text)
{
    QString t = QDateTime::currentDateTime().toString("HH:mm:ss");
    // 添加时间戳到日志
    edit->appendPlainText(QString("[%1] %2").arg(t, text));
    // 滚动到最底部
}
// 下载/上传共用：刷新进度条百分比、“前缀：done / total”标签和速度（MB/s 与 Mbps）。
// total<=0 只显示已下载量；done>=total 且速度为 0 时显示“速度：完成”。
void MainWindow::updateTransferProgress(QProgressBar *bar, QLabel *sizeLabel, QLabel *speedLabel,
                                        qint64 done, qint64 total, double mbPerSec, const QString &prefix)
{
    // 更新进度条
    if (total > 0)
    {
        bar->setValue(qBound(0, int((double(done) * 1000.0) / double(total)), 1000));              // 千分比
        bar->setFormat(QString::number((double(done) * 100.0) / double(total), 'f', 1) + "%");     // 百分比显示
        sizeLabel->setText(QString("%1：%2 / %3").arg(prefix, humanSize(done), humanSize(total))); // 显示已下载/总大小
    }
    else
    {
        sizeLabel->setText(QString("已下载：%1").arg(humanSize(done))); // 显示已下载大小
    }
    if (mbPerSec > 0.0001) // 速度大于 0.0001 MB/s 才显示，避免抖动
    {
        speedLabel->setText(QString("速度：%1 MB/s（%2 Mbps）").arg(mbPerSec, 0, 'f', 2).arg(mbPerSec * 8.0, 0, 'f', 1)); // 显示速度
    }
    else if (done > 0 && total > 0 && done >= total) // 完成状态显示“速度：完成”
        speedLabel->setText("速度：完成");           // 显示完成状态
    else
        speedLabel->setText("速度：0 MB/s"); // 显示速度为 0
}
// 下载/上传共用：取消时进度条与速度复位。
void MainWindow::resetTransferProgress(QProgressBar *bar, QLabel *speedLabel)
{
    bar->setRange(0, 100);          // 进度条范围归零
    bar->setValue(0);               // 进度条归零
    bar->setFormat("%p%");          // 进度条格式归零
    speedLabel->setText("速度：—"); // 速度标签归零
}
// 下载/上传共用：完成时进度条 100%、大小“前缀：total / total”、速度“完成”。
// allowUnknown=true 时总长未知也会把进度条置满并显示“完成”；suffix100 控制大小标签是否带（100%）。
void MainWindow::finishTransferProgress(QProgressBar *bar, QLabel *sizeLabel, QLabel *speedLabel,
                                        qint64 total, const QString &prefix, bool allowUnknown, bool suffix100)
{
    if (total > 0)
    {
        bar->setRange(0, 1000); // 进度条范围归零
        bar->setValue(1000);    // 进度条归零
        bar->setFormat("100%"); // 进度条格式归零
        sizeLabel->setText(QString("%1：%2 / %2%3")
                               .arg(prefix, humanSize(total), suffix100 ? "（100%）" : ""));
        // 显示已下载/总大小
    }
    else if (allowUnknown)
    {
        bar->setRange(0, 1000); // 进度条范围归零
        bar->setValue(1000);    // 进度条归零
        bar->setFormat("完成"); // 进度条格式归零
    }
    speedLabel->setText("速度：完成"); // 速度标签归零
}
// 自动建议保存路径：取 URL 最后一段文件名，放到系统“下载”目录；
// force=false 时如果用户手动编辑过保存路径（m_autoSave=false）就不动它。
void MainWindow::suggestSavePath(const QString &urlText, bool force)
{
    if (!m_autoSave && !force)
        return;
    QUrl u(urlText.trimmed());
    QString name = u.fileName();
    // 在这里可以添加更多的逻辑来处理自动建议的保存路径
    if (name.isEmpty())
        name = "download.bin";                                                        // 默认文件名
    QString dir = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation); // 获取系统下载目录
    if (dir.isEmpty())
        dir = QDir::homePath();                      // 如果下载目录不可用，使用用户主目录
    ui->saveEdit->setText(QDir(dir).filePath(name)); // 设置保存路径
}
// 下载链接输入变化 → 尝试同步保存文件名（仅自动模式）。
void MainWindow::onUrlChanged(const QString &text)
{
    suggestSavePath(text, false); // 仅在自动模式下更新保存路径
}
// 下载保存位置：打开文件保存对话框（默认定位到当前保存路径所在目录），选中后关闭自动建议。
void MainWindow::onBrowse()
{
    QString cur = ui->saveEdit->text().trimmed();                                                                                     // 当前保存路径
    QString dir = cur.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::DownloadLocation) : QFileInfo(cur).absolutePath(); // 获取当前保存路径所在目录或系统下载目录
    QString f = QFileDialog::getSaveFileName(this, "选择保存位置", cur.isEmpty() ? dir : cur, "所有文件 (*.*)");                      // 打开文件保存对话框
    if (!f.isEmpty())
    {
        ui->saveEdit->setText(f); // 设置保存路径
        m_autoSave = false;       // 用户手动选择保存路径，关闭自动建议
    }
}
// 下载页“运行中/空闲”切换：
//   运行中：锁定 URL、保存路径、浏览、线程数、开始；启用取消；暂停/继续由进度回调控制；
//   空闲：全部恢复，暂停/继续/取消禁用。
void MainWindow::setRunningUi(bool running)
{
    ui->urlEdit->setEnabled(!running);    // 锁定 URL
    ui->saveEdit->setEnabled(!running);   // 锁定保存路径
    ui->browseBtn->setEnabled(!running);  // 锁定浏览按钮
    ui->threadSpin->setEnabled(!running); // 锁定线程数
    ui->startBtn->setEnabled(!running);   // 开始按钮禁用
    ui->pauseBtn->setEnabled(false);      // 暂停按钮禁用
    ui->resumeBtn->setEnabled(false);     // 继续按钮禁用
    ui->cancelBtn->setEnabled(running);   // 取消按钮可用
}
// 下载页“开始下载”按钮：
//   1) URL 为空提示；保存路径为空则自动生成；
//   2) 复位进度条、大小、速度标签；
//   3) 切 UI 到运行态并调用 DownloadTask::start(url, savePath, threads)；
//   4) 如果任务进入探测/下载（isBusy）则启用暂停按钮；同步校验失败时 onFailed 已恢复 UI，不会再启用。
void MainWindow::onStart()
{
    QString urlText = ui->urlEdit->text().trimmed(); // 获取下载链接
    if (urlText.isEmpty())                           // 链接为空提示
    {
        ui->statusLabel->setText("状态：请先填写下载链接"); // 状态栏提示
        return;
    }
    QString save = ui->saveEdit->text().trimmed(); // 获取保存路径
    if (save.isEmpty())                            // 保存路径为空则自动生成
    {
        suggestSavePath(urlText, true);        // 强制生成保存路径
        m_autoSave = true;                     // 用户未手动编辑保存路径，保持自动建议模式
        save = ui->saveEdit->text().trimmed(); // 获取生成的保存路径
    }
    m_total = -1;                                                // 初始化总大小为未知
    ui->progressBar->setRange(0, 100);                           // 进度条范围归零
    ui->progressBar->setFormat("%p%");                           // 进度条格式归零
    ui->progressBar->setValue(0);                                // 进度条归零
    ui->sizeLabel->setText("大小：—");                           // 大小标签归零
    ui->speedLabel->setText("速度：—");                          // 速度标签归零
    setRunningUi(true);                                          // 切换 UI 到运行态
    m_task->start(QUrl(urlText), save, ui->threadSpin->value()); // 调用任务开始下载
    if (m_task->isBusy())                                        // 如果任务进入探测/下载状态则启用暂停按钮
        ui->pauseBtn->setEnabled(true);                          // 暂停按钮可用
}

// 继续下载：调用 resume；若任务重新进入运行态则启用暂停、禁用继续。
void MainWindow::onResume()
{
    m_task->resume();     // 调用任务继续下载
    if (m_task->isBusy()) // 如果任务重新进入运行态则启用暂停、禁用继续
    {
        ui->pauseBtn->setEnabled(true);   // 暂停按钮可用
        ui->resumeBtn->setEnabled(false); // 继续按钮禁用
    }
}
// 下载探测完成：
//   - total>0：进度条设为 0~1000（千分比显示更细），大小标签显示 0 B / 总大小；
//   - total<=0：进度条切不确定忙碌样式；
//   - 日志打印重定向后的真实地址、是否支持 Range、线程数；
//   - 只有支持 Range 才启用“暂停”（不支持时无法断点续传）。
void MainWindow::onMetaReady(qint64 total, bool rangeSupported, const QString &resolvedUrl, const QString &suggestedName)
{
    Q_UNUSED(suggestedName); // 建议文件名暂不使用
    m_total = total;         // 保存总大小
    if (total > 0)           // 总大小已知：进度条 0~1000，大小标签显示 0 B / 总大小
    {
        ui->progressBar->setRange(0, 1000); // 进度条范围设为千分比
        ui->sizeLabel->setText(QString("已下载：0 B / %1（%2 字节）")
                                   .arg(humanSize(total))
                                   .arg(total)); // 大小标签显示 0 B / 总大小
    }
    else
    {
        ui->progressBar->setRange(0, 0);                                     // 未知大小：忙碌条
        ui->sizeLabel->setText("已下载：未知（服务器未给 Content-Length）"); // 大小标签显示未知
    }
    appendLog(ui->logView, QString("目标地址：%1").arg(resolvedUrl)); // 日志打印重定向后的真实地址
    appendLog(ui->logView, QString("分段支持：%1；线程数：%2")
                               .arg(rangeSupported ? "支持 Range（多连接并行）" : "不支持（单连接整份下载）")
                               .arg(m_task->isBusy() ? QString::number(ui->threadSpin->value()) : "1"));
    // 日志打印是否支持 Range 与线程数
    ui->pauseBtn->setEnabled(rangeSupported); // 只有支持 Range 才启用“暂停”（不支持时无法断点续传）
}
// 下载进度/速度刷新（约 200ms 一次）：
//   - 更新进度条百分比；
//   - 总长已知：大小标签显示“已下载：done / total”；未知：只显示“已下载：done”；
//   - 速度标签显示 MB/s 与 Mbps（>0.0001 才更新，避免显示 0.00 抖动）；
//   - 完成状态显示“速度：完成”。
void MainWindow::onProgress(qint64 done, qint64 total, double mbPerSec)
{
    updateTransferProgress(ui->progressBar, ui->sizeLabel, ui->speedLabel, done, total, mbPerSec, "已下载");
    // 进度条/大小/速度刷新
}
// 下载已暂停：暂停禁用、继续/取消可用（输入仍锁定，因为任务未结束）。
void MainWindow::onPaused()
{
    ui->pauseBtn->setEnabled(false); // 暂停按钮禁用
    ui->resumeBtn->setEnabled(true); // 继续按钮可用
    ui->cancelBtn->setEnabled(true); // 取消按钮可用
}
// 下载成功：
//   - 恢复输入/按钮；
//   - 进度条置满并显示 100%（未知总长显示 100%）；
//   - 大小标签显示 total/total（100%），速度“完成”；
//   - 状态栏显示最终保存路径。
void MainWindow::onFinished(const QString &path)
{
    setRunningUi(false); // 恢复控件
    finishTransferProgress(ui->progressBar, ui->sizeLabel, ui->speedLabel, m_total, "已下载", true, true);
    // 进度条/大小/速度复位
    ui->statusLabel->setText("状态：下载完成 → " + path); // 状态栏显示最终保存路径
}
// 下载失败：恢复控件、进度条归零并显示“失败 — 原因”。
void MainWindow::onFailed(const QString &err)
{
    setRunningUi(false);                             // 恢复控件
    ui->progressBar->setRange(0, 100);               // 进度条范围归零
    ui->progressBar->setValue(0);                    // 进度条归零
    ui->statusLabel->setText("状态：失败 — " + err); // 状态栏显示失败原因
}

// 下载已取消：恢复控件，进度条/格式/速度复位。
void MainWindow::onCanceled()
{
    setRunningUi(false);                                    // 恢复控件
    resetTransferProgress(ui->progressBar, ui->speedLabel); // 进度条/速度复位
}
// ======================= 上传（断点续传） =======================

// 上传页“运行中/空闲”切换：锁服务器地址、文件路径、浏览按钮、分片/重试设置（如存在）；
// 运行时开始按钮禁用、取消上传可用；暂停/继续由任务状态回调控制。
void MainWindow::setUploadRunningUi(bool running)
{
    ui->uploadServerEdit->setEnabled(!running); // 锁定服务器地址
    ui->uploadFileEdit->setEnabled(!running);   // 锁定文件路径
    ui->uploadBrowseBtn->setEnabled(!running);  // 锁定浏览按钮
    ui->uploadStartBtn->setEnabled(!running);   // 开始按钮禁用
    ui->uploadPauseBtn->setEnabled(false);      // 暂停按钮禁用
    ui->uploadResumeBtn->setEnabled(false);     // 继续按钮禁用
    ui->uploadCancelBtn->setEnabled(running);   // 取消按钮可用
}
// 选择要上传的本地文件：打开文件对话框，回填路径并显示文件名/大小，同时清空旧上传进度显示。
void MainWindow::onUploadBrowse()
{
    if (m_upload->isBusy()) // 上传任务正在运行时禁止浏览文件
        return;
    QString cur = ui->uploadFileEdit->text().trimmed(); // 当前文件路径
    QString dir = cur.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::DownloadLocation) : QFileInfo(cur).absolutePath();
    // 获取当前文件路径所在目录或系统下载目录
    QString f = QFileDialog::getOpenFileName(this, "选择要上传的本地文件", cur.isEmpty() ? dir : cur, "所有文件 (*.*)");
    // 打开文件选择对话框
    if (f.isEmpty()) // 用户取消选择文件
        return;
    ui->uploadFileEdit->setText(f); // 回填文件路径
    QFileInfo fi(f);                // 获取文件信息
    ui->uploadStatusLabel->setText(QString("状态：已选择 %1（%2）").arg(fi.fileName(), humanSize(fi.size())));
    // 显示文件名和大小
    ui->uploadSizeLabel->setText(QString("进度：0 / %1").arg(humanSize(fi.size())));
    // 显示进度为 0 / 总大小
}
// 上传页“开始上传”按钮：
//   1) 服务器地址 / 本地文件为空时在状态栏提示；
//   2) 清空上传日志、进度条、大小/速度标签，切运行态；
//   3) 调用 UploadTask::start(server, file, 1MB, 3)（与参考 ul_client 默认值一致）；
//   4) 若任务进入查询/上传（isBusy）则启用暂停；同步校验失败由 onUploadFailed 复原 UI。
void MainWindow::onUploadStart()
{
    if (m_upload->isBusy()) // 上传任务正在运行时禁止再次开始
        return;
    QString server = ui->uploadServerEdit->text().trimmed(); // 获取服务器地址
    QString file = ui->uploadFileEdit->text().trimmed();     // 获取本地文件路径
    if (server.isEmpty())                                    // 服务器地址为空提示
    {
        ui->uploadStatusLabel->setText("状态：请填写服务器地址（如 http://192.168.137.227:10086）");
        // 状态栏提示
        return;
    }
    if (file.isEmpty()) // 本地文件路径为空提示
    {
        ui->uploadStatusLabel->setText("状态：请先选择要上传的本地文件"); // 状态栏提示
        return;
    }
    ui->uploadLogView->clear();                          // 清空上传日志
    ui->uploadProgressBar->setRange(0, 100);             // 进度条范围归零
    ui->uploadProgressBar->setFormat("%p%");             // 进度条格式归零
    ui->uploadProgressBar->setValue(0);                  // 进度条归零
    ui->uploadStatusLabel->setText("状态：准备上传..."); // 状态栏提示
    ui->uploadSizeLabel->setText("进度：—");             // 进度标签归零
    ui->uploadSpeedLabel->setText("速度：—");            // 速度标签归零
    m_uploadTotal = -1;                                  // 初始化总大小为未知
    setUploadRunningUi(true);                            // 切换 UI 到运行态
    // 分片与重试不在界面暴露，内部固定默认值与参考客户端 ul_client 一致：1MB/片，失败重试 3 次
    m_upload->start(QUrl(server), file, 1024 * 1024, 3); // 调用任务开始上传
    if (m_upload->isBusy())                              // 若任务进入查询/上传状态则启用暂停按钮
        ui->uploadPauseBtn->setEnabled(true);            // Probing / Uploading 都可暂停
}
// 继续上传：调用 resume；若任务重新运行则暂停可用、继续禁用、取消可用。
void MainWindow::onUploadResume()
{
    m_upload->resume(); // 继续上传
    if (m_upload->isBusy())
    {                                           // 若任务重新运行则暂停可用、继续禁用、取消可用
        ui->uploadPauseBtn->setEnabled(true);   // 暂停按钮可用
        ui->uploadResumeBtn->setEnabled(false); // 继续按钮禁用
        ui->uploadCancelBtn->setEnabled(true);  // 取消按钮可用
    }
}
// 拿到服务端断点信息：
//   - 日志记录文件名、16 位标识 hash、本地大小（标识对不上时可用于排查）；
//   - 进度条按“服务端已收 / 总大小”先展示已有进度，界面在“断点续传”时不会从 0 开始跳。
void MainWindow::onUploadMeta(const QString &hash, const QString &fileName, qint64 total, qint64 existingBytes)
{
    m_uploadTotal = total;                                                                                                   // 总大小
    appendLog(ui->uploadLogView, QString("文件：%1；服务端文件标识：%2；本地大小：%3 字节").arg(fileName, hash).arg(total)); // 日志记录文件名、标识、总大小
    if (total > 0)
    {
        ui->uploadProgressBar->setRange(0, 1000);                                                                         // 进度条范围归零
        int v = int((double(existingBytes) * 1000.0) / double(total));                                                    // 千分比
        ui->uploadProgressBar->setValue(qBound(0, v, 1000));                                                              // 进度条归零
        ui->uploadProgressBar->setFormat(QString::number((double(existingBytes) * 100.0) / double(total), 'f', 1) + "%"); // 百分比显示
        ui->uploadSizeLabel->setText(QString("进度：%1 / %2").arg(humanSize(existingBytes), humanSize(total)));           // 显示已上传/总大小
    }
}
// 上传进度/速度刷新（约 200ms 一次）：
//   - 进度条百分比 + 格式串（如 45.2%）；
//   - “进度：已上传 / 总大小”标签；
//   - 速度标签显示 MB/s 与 Mbps，传完显示“速度：完成”。
void MainWindow::onUploadProgress(qint64 done, qint64 total, double mbPerSec)
{
    if (total > 0)
        updateTransferProgress(ui->uploadProgressBar, ui->uploadSizeLabel, ui->uploadSpeedLabel,
                               done, total, mbPerSec, "进度"); // 显示已上传/总大小
}
// 上传已暂停：暂停禁用、继续/取消可用（输入仍锁定）。
void MainWindow::onUploadPaused()
{
    ui->uploadPauseBtn->setEnabled(false); // 暂停按钮禁用
    ui->uploadResumeBtn->setEnabled(true); // 继续按钮可用
    ui->uploadCancelBtn->setEnabled(true); // 取消按钮可用
}
// 上传成功：
//   - 恢复输入/按钮；
//   - 进度条置满 100%，大小标签显示 total/total；
//   - 速度“完成”，状态栏提示服务端最终位置 filedir/<文件名>。
void MainWindow::onUploadFinished(const QString &fileName, qint64 total)
{
    setUploadRunningUi(false); // 恢复控件
    finishTransferProgress(ui->uploadProgressBar, ui->uploadSizeLabel, ui->uploadSpeedLabel,
                           total, "已上传", true, true);                           // 进度条/大小/速度显示完成
    ui->uploadStatusLabel->setText("状态：上传完成 → 服务端 filedir/" + fileName); // 状态栏提示
}
// 上传失败：恢复控件，状态标签显示“失败 — 原因”；
// 服务端已确认分片仍保留，用户可直接再点开始续传。
void MainWindow::onUploadFailed(const QString &err)
{
    setUploadRunningUi(false);                             // 恢复控件
    ui->uploadStatusLabel->setText("状态：失败 — " + err); // 状态栏提示
}
// 上传已取消：恢复控件并复位进度条 0%、速度、状态。
void MainWindow::onUploadCanceled()
{
    setUploadRunningUi(false);                                          // 恢复控件
    resetTransferProgress(ui->uploadProgressBar, ui->uploadSpeedLabel); // 复位进度条/速度
    ui->uploadStatusLabel->setText("状态：已取消");                     // 状态栏提示
}
