cmake_minimum_required(VERSION 3.16)

project(OpenGLAndFFmpeg VERSION 0.1 LANGUAGES CXX)

set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Widgets Multimedia LinguistTools)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Widgets Multimedia LinguistTools)
find_package(Threads REQUIRED)

if(APPLE)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
        set(PROJECT_FFMPEG_ROOT
            ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/ffmpeg/macos-arm64
        )
    else()
        set(PROJECT_FFMPEG_ROOT
            ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/ffmpeg/macos-x64
        )
    endif()
else()
    set(PROJECT_FFMPEG_ROOT
        ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/ffmpeg
    )
endif()

set(FFMPEG_ROOT_HINTS ${PROJECT_FFMPEG_ROOT})

find_path(FFMPEG_INCLUDE_DIR
    NAMES libavformat/avformat.h
    PATHS ${FFMPEG_ROOT_HINTS}
    PATH_SUFFIXES include
    REQUIRED
    NO_DEFAULT_PATH
)

find_library(AVFORMAT_LIBRARY
    NAMES avformat
    PATHS ${FFMPEG_ROOT_HINTS}
    PATH_SUFFIXES lib
    REQUIRED
    NO_DEFAULT_PATH
)

find_library(AVCODEC_LIBRARY
    NAMES avcodec
    PATHS ${FFMPEG_ROOT_HINTS}
    PATH_SUFFIXES lib
    REQUIRED
    NO_DEFAULT_PATH
)

find_library(AVUTIL_LIBRARY
    NAMES avutil
    PATHS ${FFMPEG_ROOT_HINTS}
    PATH_SUFFIXES lib
    REQUIRED
    NO_DEFAULT_PATH
)

find_library(SWSCALE_LIBRARY
    NAMES swscale
    PATHS ${FFMPEG_ROOT_HINTS}
    PATH_SUFFIXES lib
    REQUIRED
    NO_DEFAULT_PATH
)

find_library(SWRESAMPLE_LIBRARY
    NAMES swresample
    PATHS ${FFMPEG_ROOT_HINTS}
    PATH_SUFFIXES lib
    REQUIRED
    NO_DEFAULT_PATH
)

message(STATUS "Using bundled FFmpeg from: ${PROJECT_FFMPEG_ROOT}")

set(TS_FILES OpenGLAndFFmpeg_zh_CN.ts)

set(PROJECT_SOURCES
        audiobufferdevice.cpp
        audiobufferdevice.h
        audiooutputcontroller.cpp
        audiooutputcontroller.h
        main.cpp
        packetqueue.cpp
        packetqueue.h
        playbackclock.cpp
        playbackclock.h
        playbackcontrol.h
        playbacksession.cpp
        playbacksession.h
        playerstate.h
        ffmpegplayer.cpp
        ffmpegplayer.h
        videowidget.cpp
        videowidget.h
        widgetvideo.cpp
        widgetvideo.h
        ${TS_FILES}
)

if(${QT_VERSION_MAJOR} GREATER_EQUAL 6)
    qt_add_executable(OpenGLAndFFmpeg
        MANUAL_FINALIZATION
        ${PROJECT_SOURCES}
    )
# Define target properties for Android with Qt 6 as:
#    set_property(TARGET OpenGLAndFFmpeg APPEND PROPERTY QT_ANDROID_PACKAGE_SOURCE_DIR
#                 ${CMAKE_CURRENT_SOURCE_DIR}/android)
# For more information, see https://doc.qt.io/qt-6/qt-add-executable.html#target-creation

    qt_create_translation(QM_FILES ${CMAKE_SOURCE_DIR} ${TS_FILES})
else()
    if(ANDROID)
        add_library(OpenGLAndFFmpeg SHARED
            ${PROJECT_SOURCES}
        )
# Define properties for Android with Qt 5 after find_package() calls as:
#    set(ANDROID_PACKAGE_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/android")
    else()
        add_executable(OpenGLAndFFmpeg
            ${PROJECT_SOURCES}
        )
    endif()

    qt5_create_translation(QM_FILES ${CMAKE_SOURCE_DIR} ${TS_FILES})
endif()

target_include_directories(OpenGLAndFFmpeg PRIVATE ${FFMPEG_INCLUDE_DIR})

target_link_libraries(OpenGLAndFFmpeg PRIVATE
    Qt${QT_VERSION_MAJOR}::Widgets
    Qt${QT_VERSION_MAJOR}::Multimedia
    Threads::Threads
    ${AVFORMAT_LIBRARY}
    ${AVCODEC_LIBRARY}
    ${AVUTIL_LIBRARY}
    ${SWSCALE_LIBRARY}
    ${SWRESAMPLE_LIBRARY}
)

# Qt for iOS sets MACOSX_BUNDLE_GUI_IDENTIFIER automatically since Qt 6.1.
# If you are developing for iOS or macOS you should consider setting an
# explicit, fixed bundle identifier manually though.
if(${QT_VERSION} VERSION_LESS 6.1.0)
  set(BUNDLE_ID_OPTION MACOSX_BUNDLE_GUI_IDENTIFIER com.example.OpenGLAndFFmpeg)
endif()
set_target_properties(OpenGLAndFFmpeg PROPERTIES
    ${BUNDLE_ID_OPTION}
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}
    MACOSX_BUNDLE TRUE
    WIN32_EXECUTABLE TRUE
)

include(GNUInstallDirs)
install(TARGETS OpenGLAndFFmpeg
    BUNDLE DESTINATION .
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

if(QT_VERSION_MAJOR EQUAL 6)
    qt_finalize_executable(OpenGLAndFFmpeg)
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(playbackcore_tests
        tests/playbackcore_tests.cpp
        packetqueue.cpp
        packetqueue.h
        playbackclock.cpp
        playbackclock.h
    )
    target_include_directories(playbackcore_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${FFMPEG_INCLUDE_DIR}
    )
    target_link_libraries(playbackcore_tests PRIVATE
        Threads::Threads
        ${AVCODEC_LIBRARY}
        ${AVUTIL_LIBRARY}
    )
    add_test(NAME playbackcore_tests COMMAND playbackcore_tests)

    add_executable(playbacksession_tests
        tests/playbacksession_tests.cpp
        audiobufferdevice.cpp
        audiobufferdevice.h
        audiooutputcontroller.cpp
        audiooutputcontroller.h
        ffmpegplayer.cpp
        ffmpegplayer.h
        packetqueue.cpp
        packetqueue.h
        playbackclock.cpp
        playbackclock.h
        playbackcontrol.h
        playbacksession.cpp
        playbacksession.h
        playerstate.h
    )
    target_include_directories(playbacksession_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${FFMPEG_INCLUDE_DIR}
    )
    target_link_libraries(playbacksession_tests PRIVATE
        Qt${QT_VERSION_MAJOR}::Gui
        Qt${QT_VERSION_MAJOR}::Multimedia
        Threads::Threads
        ${AVFORMAT_LIBRARY}
        ${AVCODEC_LIBRARY}
        ${AVUTIL_LIBRARY}
        ${SWSCALE_LIBRARY}
        ${SWRESAMPLE_LIBRARY}
    )
    add_test(NAME playbacksession_tests COMMAND playbacksession_tests)
endif()
