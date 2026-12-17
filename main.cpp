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

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName("HttpDownloadTester");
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

    MainWindow w; // 主窗口：构造函数里完成所有信号槽连接与初始状态
    w.show();
    return app.exec();
}

