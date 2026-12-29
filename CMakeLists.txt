cmake_minimum_required(VERSION 3.16)

project(QtWbServerLinet VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

# Qt 6.5 及以上：Windows 用 6.5.3，Linux 用系统 Qt 6（如 Ubuntu 的 6.10.2）
find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets Network)

if(WIN32)
    set(_QTWB_GUI_TYPE WIN32)
else()
    set(_QTWB_GUI_TYPE)
endif()

add_executable(QtWbServerLinet ${_QTWB_GUI_TYPE}
    main_gui.cpp
    mainwindow.cpp
    mainwindow.h
    mainwindow.ui
    downloadtask.cpp
    downloadtask.h
    uploadtask.cpp
    uploadtask.h
    httputil.h
    resources.qrc
)

target_link_libraries(QtWbServerLinet PRIVATE Qt6::Widgets Qt6::Network)

# 命令行测试版（与 GUI 共用 DownloadTask / UploadTask）：下载 / --upload 上传
add_executable(QtWbServerLinetCLI
    main_cli.cpp
    downloadtask.cpp
    downloadtask.h
    uploadtask.cpp
    uploadtask.h
    httputil.h
)
target_link_libraries(QtWbServerLinetCLI PRIVATE Qt6::Network)

# Visual Studio 2026（MSVC）预设：让 F5 调试时也能找到 Qt 6.5.3 MSVC 运行库 DLL
if(MSVC)
    set_target_properties(QtWbServerLinet PROPERTIES
        VS_DEBUGGER_ENVIRONMENT "PATH=D:/Qt/6.5.3/msvc2019_64/bin;%PATH%"
        VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
endif()

# 默认只在 Release 下关闭控制台（WIN32 已处理），Debug/Release 均可直接构建
install(TARGETS QtWbServerLinet QtWbServerLinetCLI
    RUNTIME DESTINATION .
)

# Linux：安装图形界面启动器、样式表与 .desktop 桌面入口
if(UNIX AND NOT APPLE)
    get_filename_component(_QTWB_LINUX_PREFIX "${CMAKE_INSTALL_PREFIX}" ABSOLUTE)
    configure_file(QtWbServerLinet.desktop.in
        "${CMAKE_CURRENT_BINARY_DIR}/QtWbServerLinet.desktop" @ONLY)
    install(PROGRAMS start-linux.sh DESTINATION .)
    install(FILES style.qss DESTINATION .)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/QtWbServerLinet.desktop" DESTINATION .)
endif()

# Release 打包：cmake --build ... && cmake --install build --config Release --prefix dist/QtWbServerLinet-win64
# 说明：qt_generate_deploy_app_script 在含空格的路径（C++VS pro）下会生成未加引号的脚本报错，
# 这里直接调用 windeployqt（参数均已加引号）完成部署。
if(WIN32)
    get_target_property(_qmake_exe Qt6::qmake IMPORTED_LOCATION)
    get_filename_component(_qt_bin_dir "${_qmake_exe}" DIRECTORY)
    find_program(WINDEPLOYQT_EXECUTABLE windeployqt HINTS "${_qt_bin_dir}" NO_DEFAULT_PATH)
    if(WINDEPLOYQT_EXECUTABLE)
        install(CODE "
            if(IS_ABSOLUTE \"\${CMAKE_INSTALL_PREFIX}\")
                set(_deploy_prefix \"\${CMAKE_INSTALL_PREFIX}\")
            else()
                get_filename_component(_deploy_prefix \"\${CMAKE_INSTALL_PREFIX}\" ABSOLUTE BASE_DIR \"${CMAKE_SOURCE_DIR}\")
            endif()
            message(STATUS \"Running windeployqt: \${_deploy_prefix}/QtWbServerLinet.exe\")
            execute_process(
                COMMAND \"${WINDEPLOYQT_EXECUTABLE}\" --no-translations
                        \"\${_deploy_prefix}/QtWbServerLinet.exe\"
                WORKING_DIRECTORY \"\${_deploy_prefix}\"
                RESULT_VARIABLE _windeployqt_rc
            )
            if(NOT _windeployqt_rc EQUAL 0)
                message(FATAL_ERROR \"windeployqt 失败，退出码 \${_windeployqt_rc}\")
            endif()
        ")
    else()
        message(WARNING "未找到 windeployqt，install 时不会自动部署 Qt 运行库")
    endif()
endif()
