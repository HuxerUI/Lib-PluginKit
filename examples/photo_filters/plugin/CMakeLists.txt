cmake_minimum_required(VERSION 3.24)
project(PhotoStudioFilters LANGUAGES CXX)

set(HUXERUI_HOME "$ENV{HUXERUI_HOME}" CACHE PATH "HuxerUI SDK directory")
if (ANDROID OR IOS)
    find_package(HuxerUI CONFIG REQUIRED COMPONENTS static PATHS "${HUXERUI_HOME}"
        NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
else()
    find_package(HuxerUI CONFIG REQUIRED COMPONENTS shared HINTS "${HUXERUI_HOME}")
endif()

set(PHOTO_STUDIO_SDK "" CACHE PATH "SDK published by the Photo Studio preview")
if (NOT EXISTS "${PHOTO_STUDIO_SDK}/photo/image_filter.bindings.h")
    message(FATAL_ERROR "Set PHOTO_STUDIO_SDK to the sdk directory published by the preview build")
endif()
include("${PHOTO_STUDIO_SDK}/PluginKit.cmake")
if (IOS)
    get_filename_component(kit "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
    huxerui_add_app(photo_studio_warm SOURCES image_filter.cpp platform/ios/Extension/entry.cpp)
    huxerui_use_library(photo_studio_warm TARGET HuxerUI::PluginKit PATH "${kit}")
    if (TARGET HuxerUI::RemoteRender)
        huxerui_use_library(photo_studio_warm TARGET HuxerUI::RemoteRender)
    else ()
        huxerui_use_library(photo_studio_warm
            TARGET HuxerUI::RemoteRender
            URL "https://github.com/HuxerUI/Lib-RemoteRender.git"
            COMMIT "d1a50b822d309be3db63b262f4c4e6337ae438de"
        )
    endif ()
    target_include_directories(photo_studio_warm PRIVATE "${PHOTO_STUDIO_SDK}"
        "${kit}/platform/ios/PluginKit/Sources/PluginKitBridge/include")
    target_compile_definitions(photo_studio_warm PRIVATE PHOTO_TRANSFORM=WarmTone PHOTO_WARM_PANEL)
    target_compile_options(photo_studio_warm PRIVATE -fapplication-extension)
    set(plugin_id example.photo.warm)
    set(label "Warm Tone")
    set(description "Lift reds and soften blues for an amber finish.")
    set(package_target ios-arm64)
    set(cpp_abi "")
    set(execution_modes [=["worker_process"]=])
    set(panel_extension [=[,
    {"point": "example.photo-filter-panels"}]=])
    configure_file(plugin.json.in "${CMAKE_CURRENT_BINARY_DIR}/plugin.json" @ONLY)
    return()
endif ()
if (NOT TARGET HuxerUI::RemoteRender)
    include(FetchContent)
    FetchContent_Declare(huxerui_remote_render
        GIT_REPOSITORY "https://github.com/HuxerUI/Lib-RemoteRender.git"
        GIT_TAG "d1a50b822d309be3db63b262f4c4e6337ae438de"
    )
    FetchContent_MakeAvailable(huxerui_remote_render)
endif ()

function(add_photo_filter target label description transform)
    set(plugin_id "example.photo.${target}")
    add_library(${target} SHARED image_filter.cpp)
    target_compile_definitions(${target} PRIVATE PHOTO_TRANSFORM=${transform})
    set(execution_modes [=["in_process", "worker_process"]=])
    set(panel_extension "")
    if (target STREQUAL "warm")
        target_compile_definitions(${target} PRIVATE PHOTO_WARM_PANEL)
        target_link_libraries(${target} PRIVATE HuxerUI::RemoteRender)
        set(panel_extension [=[,
    {"point": "example.photo-filter-panels"}]=])
    endif()
    hpk_add_plugin(${target} MANIFEST plugin.json.in)
endfunction()

add_photo_filter(mono "Black & White" "Turn color into neutral tones." Monochrome)
add_photo_filter(warm "Warm Tone" "Lift reds and soften blues for an amber finish." WarmTone)
