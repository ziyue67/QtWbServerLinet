# 命令行版 qmake 工程（无 GUI，共用 DownloadTask / UploadTask）：下载 + --upload 上传
QT += core network
QT -= gui

CONFIG += c++17 console release
TEMPLATE = app
TARGET = QtWbServerLinetCLI

SOURCES += \
    main_cli.cpp \
    downloadtask.cpp \
    uploadtask.cpp

HEADERS += \
    downloadtask.h \
    uploadtask.h \
    httputil.h
