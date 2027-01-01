cmake_minimum_required(VERSION 3.16)

project(StreamRec VERSION 0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Qt6 REQUIRED COMPONENTS Core Quick Qml)

qt_standard_project_setup(REQUIRES 6.8)

qt_add_executable(appStreamRec
    main.cpp
    engine/RecordingEngine.cpp
    engine/Config.h
    engine/DvrSettings.h
    engine/StorageManager.h
    engine/CameraController.h
    engine/VideoEncoder.h
    engine/SegmentMuxer.h
    engine/RecordingEngine.h
    engine/CameraController.h
    engine/RtspPublisher.h
    engine/PreviewProvider.h
    engine/PlaybackController.h
    engine/VideoPlayer.h
    engine/SegmentMuxerManager.h
)

qt_add_qml_module(appStreamRec
    URI StreamRec
    QML_FILES
        Main.qml
)

# Qt for iOS sets MACOSX_BUNDLE_GUI_IDENTIFIER automatically since Qt 6.1.
# If you are developing for iOS or macOS you should consider setting an
# explicit, fixed bundle identifier manually though.
set_target_properties(appStreamRec PROPERTIES
#    MACOSX_BUNDLE_GUI_IDENTIFIER com.example.appStreamRec
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}
    MACOSX_BUNDLE TRUE
    WIN32_EXECUTABLE TRUE
)

target_link_libraries(appStreamRec
    PRIVATE Qt6::Quick
    Qt6::Core
    Qt6::Qml
    mediandk       # AMediaCodec / AMediaFormat / AMediaMuxer
    camera2ndk     # ACameraManager / ACameraDevice / ACaptureRequest
    android        # ANativeWindow
    log            # __android_log_print
)

# FFmpeg
set(FFMPEG_DIR ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/ffmpeg)
set(FFMPEG_LIB ${CMAKE_CURRENT_SOURCE_DIR}/android/libs/${ANDROID_ABI})
target_include_directories(appStreamRec PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${FFMPEG_DIR}/include
)

if(ANDROID)
    target_link_libraries(appStreamRec PRIVATE
        ${FFMPEG_LIB}/libavformat.so
        ${FFMPEG_LIB}/libavcodec.so
        ${FFMPEG_LIB}/libavutil.so
        ${FFMPEG_LIB}/libswscale.so
        ${FFMPEG_LIB}/libswresample.so
    )
endif()

set_target_properties(appStreamRec PROPERTIES
    QT_ANDROID_MIN_SDK_VERSION 24      # AMediaMuxer 需要 API 24
    QT_ANDROID_PACKAGE_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/android"
)

include(GNUInstallDirs)
install(TARGETS appStreamRec
    BUNDLE DESTINATION .
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
