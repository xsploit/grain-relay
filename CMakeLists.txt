cmake_minimum_required(VERSION 3.25)
project(GrainRelay VERSION 0.2.2 LANGUAGES CXX)

set(SMTG_ENABLE_VSTGUI_SUPPORT OFF CACHE BOOL "" FORCE)
set(SMTG_ENABLE_VST3_PLUGIN_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SMTG_ENABLE_VST3_HOSTING_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SMTG_CREATE_PLUGIN_LINK OFF CACHE BOOL "" FORCE)
set(SMTG_RUN_VST_VALIDATOR OFF CACHE BOOL "" FORCE)
set(VST3_SDK_DIR "" CACHE PATH "Path to the Steinberg VST3 SDK 3.8.1 checkout")
if(NOT EXISTS "${VST3_SDK_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "Set VST3_SDK_DIR to a recursive checkout of the VST3 SDK.")
endif()
add_subdirectory("${VST3_SDK_DIR}" vst3sdk)

smtg_add_vst3plugin(GrainRelay PACKAGE_NAME "Grain Relay" SOURCES_LIST
    src/entry.cpp src/plugin.cpp src/editor.cpp "${VST3_SDK_DIR}/public.sdk/source/main/dllmain.cpp"
    "${VST3_SDK_DIR}/public.sdk/source/common/memorystream.cpp"
    src/engine.cpp src/waves.cpp src/modulation.cpp src/ReferenceBank.cpp src/ReferenceOscillator.cpp src/reference_voice.cpp src/insert_effects.cpp
)
target_compile_features(GrainRelay PRIVATE cxx_std_20)
target_compile_definitions(GrainRelay PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE
    GRAIN_RELAY_VERSION="${PROJECT_VERSION}")
target_link_libraries(GrainRelay PRIVATE sdk user32 gdi32 msimg32 comdlg32 gdiplus shell32 ole32)

option(GRAIN_RELAY_WEB_EDITOR "Build the Windows WebView2 editor" ON)
if(GRAIN_RELAY_WEB_EDITOR)
    set(WEBVIEW2_SDK_DIR "" CACHE PATH "Microsoft.Web.WebView2 NuGet package directory")
    if(NOT WEBVIEW2_SDK_DIR)
        file(GLOB webview2_packages LIST_DIRECTORIES true "$ENV{USERPROFILE}/.nuget/packages/microsoft.web.webview2/*")
        list(SORT webview2_packages COMPARE NATURAL ORDER DESCENDING)
        foreach(package IN LISTS webview2_packages)
            if(EXISTS "${package}/build/native/include/WebView2.h"
                AND EXISTS "${package}/build/native/x64/WebView2LoaderStatic.lib")
                set(WEBVIEW2_SDK_DIR "${package}")
                break()
            endif()
        endforeach()
    endif()
    if(NOT EXISTS "${WEBVIEW2_SDK_DIR}/build/native/x64/WebView2LoaderStatic.lib")
        message(FATAL_ERROR "Set WEBVIEW2_SDK_DIR to an extracted Microsoft.Web.WebView2 NuGet SDK package.")
    endif()
    target_sources(GrainRelay PRIVATE src/web_editor.cpp src/web_editor_config.cpp)
    target_include_directories(GrainRelay SYSTEM PRIVATE "${WEBVIEW2_SDK_DIR}/build/native/include")
    target_compile_definitions(GrainRelay PRIVATE RELAY_WITH_WEB_EDITOR=1)
    target_link_libraries(GrainRelay PRIVATE oleaut32 shlwapi version
        "${WEBVIEW2_SDK_DIR}/build/native/x64/WebView2LoaderStatic.lib")

    add_custom_target(GrainRelayWebAssets
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/assets/WebEditor"
            "$<TARGET_FILE_DIR:GrainRelay>/../Resources/WebEditor"
        VERBATIM)
    add_dependencies(GrainRelay GrainRelayWebAssets)

    add_executable(GrainRelayWebCheck test/web_editor_host.cpp
        "${VST3_SDK_DIR}/public.sdk/source/vst/hosting/module_win32.cpp"
        "${VST3_SDK_DIR}/public.sdk/source/common/memorystream.cpp")
    target_compile_features(GrainRelayWebCheck PRIVATE cxx_std_20)
    target_compile_definitions(GrainRelayWebCheck PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
    target_link_libraries(GrainRelayWebCheck PRIVATE sdk_hosting sdk user32 gdi32 shlwapi shell32 ole32 ws2_32)
    if(MSVC)
        target_compile_options(GrainRelayWebCheck PRIVATE /Zc:char8_t- /utf-8)
    endif()
endif()
if(MSVC)
    target_compile_options(GrainRelay PRIVATE /W4 /utf-8 /fp:strict)
endif()

add_executable(GrainRelayCheck test/host.cpp "${VST3_SDK_DIR}/public.sdk/source/vst/hosting/module_win32.cpp" "${VST3_SDK_DIR}/public.sdk/source/common/memorystream.cpp")
target_compile_features(GrainRelayCheck PRIVATE cxx_std_20)
target_compile_definitions(GrainRelayCheck PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_libraries(GrainRelayCheck PRIVATE sdk_hosting sdk user32 gdi32 shlwapi shell32)

add_executable(GrainRelayPresetCheck
    test/preset.cpp
    "${VST3_SDK_DIR}/public.sdk/source/vst/hosting/module_win32.cpp"
    "${VST3_SDK_DIR}/public.sdk/source/common/memorystream.cpp"
)
target_compile_features(GrainRelayPresetCheck PRIVATE cxx_std_20)
target_compile_definitions(GrainRelayPresetCheck PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_libraries(GrainRelayPresetCheck PRIVATE sdk_hosting sdk user32 gdi32 shlwapi shell32)

add_executable(GrainRelayInsertCheck test/inserts.cpp src/insert_effects.cpp)
target_compile_features(GrainRelayInsertCheck PRIVATE cxx_std_20)
target_compile_definitions(GrainRelayInsertCheck PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)

add_executable(GrainRelayTransactionCheck test/transaction.cpp
    src/plugin.cpp src/editor.cpp src/engine.cpp src/waves.cpp src/modulation.cpp
    src/ReferenceBank.cpp src/ReferenceOscillator.cpp src/reference_voice.cpp src/insert_effects.cpp
    "${VST3_SDK_DIR}/public.sdk/source/common/memorystream.cpp"
)
target_compile_features(GrainRelayTransactionCheck PRIVATE cxx_std_20)
target_compile_definitions(GrainRelayTransactionCheck PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_libraries(GrainRelayTransactionCheck PRIVATE sdk_hosting sdk user32 gdi32 msimg32 comdlg32 gdiplus shell32 ole32)

if(MSVC)
    target_compile_options(GrainRelayCheck PRIVATE /Zc:char8_t-)
    target_compile_options(GrainRelayPresetCheck PRIVATE /Zc:char8_t-)
    target_compile_options(GrainRelayInsertCheck PRIVATE /fp:strict)
endif()
