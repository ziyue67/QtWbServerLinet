// ============================================================================
// 文件：main_gui.cpp
// 作用：GUI 入口（QApplication + MainWindow）。
//   - 启动时加载 QSS：优先 exe 同目录 style.qss（方便用户改样式），没有就用
//     Qt 资源 :/style.qss（resources.qrc 内嵌，打包后也不依赖外部文件）；
//   - 调试/验收环境变量：
//       HFW_SCREENSHOT=xxx.png      窗口显示 1.5 秒后自截图并退出
//       HFW_SCREENSHOT_TAB=upload   截图前切到“上传（断点续传）”页签
// ============================================================================
#include "mainwindow.h"
#include <QApplication>
#include <QFile>
#include <QTimer>
#include <QPixmap>
#include <QTabWidget>

// 程序入口：初始化 QApplication → 加载 QSS → 创建并显示主窗口 → 进入事件循环。
int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName("QtWbServerLinet");
    QApplication::setOrganizationName("WebFileServer");
    app.setStyle("Fusion"); // 统一各 Windows 版本的基础风格，搭配 QSS 效果稳定

    // 加载 QSS：优先使用 exe 同目录的 style.qss（方便改样式），没有就用内嵌资源
    {
        QFile qss(QCoreApplication::applicationDirPath() + "/style.qss");
        if (!qss.exists())
            qss.setFileName(":/style.qss");
        if (qss.open(QIODevice::ReadOnly))
            app.setStyleSheet(QString::fromUtf8(qss.readAll()));
    }

    MainWindow w; // 主窗口构造里完成所有信号槽连接与初始状态
    // 截图/演示用：HFW_SCREENSHOT_TAB=upload 时可切到上传页
    QString shotTab = qEnvironmentVariable("HFW_SCREENSHOT_TAB");
    if (shotTab == "upload")
    {
        if (auto *tabs = w.findChild<QTabWidget *>("mainTab"))
            tabs->setCurrentIndex(1);
    }
    w.show();

    // 可选：HFW_SCREENSHOT=绝对路径.png，窗口自截图后退出
    QString shot = qEnvironmentVariable("HFW_SCREENSHOT");
    if (!shot.isEmpty())
    {
        QTimer::singleShot(1500, [&w, &app, shot]() {
            w.grab().save(shot);
            app.quit();
        });
    }
    return app.exec();
}
