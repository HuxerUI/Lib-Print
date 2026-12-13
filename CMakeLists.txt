cmake_minimum_required(VERSION 3.20)

# CMake initializes Apple deployment defaults during the first project() call.
# Explicit settings and toolchains retain ownership of their target platform.
if (CMAKE_HOST_APPLE AND (NOT CMAKE_SYSTEM_NAME OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        AND NOT CMAKE_TOOLCHAIN_FILE AND "$ENV{CMAKE_TOOLCHAIN_FILE}" STREQUAL ""
        AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET AND "$ENV{MACOSX_DEPLOYMENT_TARGET}" STREQUAL "")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS deployment target")
endif ()

project(print VERSION 0.1.0 LANGUAGES NONE)

include("${CMAKE_CURRENT_SOURCE_DIR}/HuxerUIProject.cmake")
if (HUXERUI_PROJECT_PLAN_ONLY)
    return()
endif ()

file(GLOB_RECURSE LIBRARY_SOURCE_FILES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cxx"
)
if (ANDROID)
    file(GLOB_RECURSE LIBRARY_ANDROID_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/android/src/main/cpp/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/android/src/main/cpp/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/android/src/main/cpp/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_ANDROID_SOURCE_FILES})
endif ()
if (WIN32)
    file(GLOB_RECURSE LIBRARY_WINDOWS_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/src/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_WINDOWS_SOURCE_FILES})
endif ()
if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
    list(APPEND LIBRARY_SOURCE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/platform/cups/src/print_queue.cpp")
    file(GLOB_RECURSE LIBRARY_LINUX_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/linux/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/linux/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/linux/src/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_LINUX_SOURCE_FILES})
endif ()
if (APPLE AND NOT IOS)
    list(APPEND LIBRARY_SOURCE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/platform/cups/src/print_queue.cpp")
    file(GLOB_RECURSE LIBRARY_MACOS_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.cxx"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.mm"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_MACOS_SOURCE_FILES})
endif ()
if (IOS)
    list(APPEND LIBRARY_SOURCE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/platform/ios/src/print_ios.mm")
endif ()
if (EMSCRIPTEN)
    file(GLOB_RECURSE LIBRARY_WEB_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/src/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_WEB_SOURCE_FILES})
endif ()

huxerui_add_library(huxerui_print
        SOURCES
            ${LIBRARY_SOURCE_FILES}
        RESOURCES
            resources
        RESOURCE_NAMESPACE
            huxerui_print
)

add_library(HuxerUI::Print ALIAS huxerui_print)

if (HUXERUI_LIBRARY_GRAPH_ONLY)
    return()
endif ()

target_include_directories(huxerui_print PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:include>"
)

if (APPLE)
    target_compile_options(huxerui_print PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
    target_link_libraries(huxerui_print PRIVATE "-framework CoreGraphics" "-framework ImageIO")
    if (IOS)
        target_link_libraries(huxerui_print PRIVATE "-framework UIKit")
    else ()
        target_link_libraries(huxerui_print PRIVATE "-framework AppKit"
                "-framework ApplicationServices" cups)
    endif ()
endif ()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PRINT_LINUX REQUIRED IMPORTED_TARGET gtk4>=4.14 cairo-pdf poppler-glib>=0.82)
    find_package(Cups REQUIRED)
    target_compile_definitions(huxerui_print PRIVATE HUXERUI_PRINT_PLATFORM_BACKEND)
    target_link_libraries(huxerui_print PRIVATE PkgConfig::PRINT_LINUX Cups::Cups)
endif ()

if (WIN32)
    target_link_libraries(huxerui_print PRIVATE comdlg32 gdi32 ole32 winspool windowscodecs)
    if (MSVC)
        target_link_libraries(huxerui_print PRIVATE d2d1 d3d11 windows.data.pdf windowsapp)
    endif ()
endif ()

if (EMSCRIPTEN)
    set(HUXERUI_PRINT_PDFJS_DIR "" CACHE PATH "Offline PDF.js package directory for browser printing")
    if (NOT HUXERUI_PRINT_PDFJS_DIR)
        include(FetchContent)
        if (POLICY CMP0135)
            cmake_policy(SET CMP0135 NEW)
        endif ()
        FetchContent_Declare(huxerui_print_pdfjs
                URL "https://registry.npmjs.org/pdfjs-dist/-/pdfjs-dist-5.4.530.tgz"
                URL_HASH SHA256=1705c73bde40396960cc494db060f3b3d3106d08420dcd75340910acf954af13
                SOURCE_SUBDIR huxerui-unused
        )
        FetchContent_MakeAvailable(huxerui_print_pdfjs)
        set(HUXERUI_PRINT_PDFJS_DIR "${huxerui_print_pdfjs_SOURCE_DIR}")
    endif ()
    target_compile_definitions(huxerui_print PRIVATE HUXERUI_PRINT_HAVE_PDFJS)
    target_link_options(huxerui_print INTERFACE
            "SHELL:--preload-file \"${HUXERUI_PRINT_PDFJS_DIR}/legacy/build/pdf.min.mjs@/huxerui-print/pdf.min.mjs\""
            "SHELL:--preload-file \"${HUXERUI_PRINT_PDFJS_DIR}/legacy/build/pdf.worker.min.mjs@/huxerui-print/pdf.worker.min.mjs\""
            "SHELL:--preload-file \"${HUXERUI_PRINT_PDFJS_DIR}/cmaps@/huxerui-print/cmaps\""
            "SHELL:--preload-file \"${HUXERUI_PRINT_PDFJS_DIR}/LICENSE@/huxerui-print/LICENSE\""
    )
endif ()
