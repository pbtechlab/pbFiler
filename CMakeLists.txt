cmake_minimum_required(VERSION 3.24)

project(pbFiler VERSION 0.1.50 LANGUAGES C CXX)

if(APPLE)
    enable_language(OBJCXX)
    if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
        set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS version" FORCE)
    endif()
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
    set(CMAKE_OBJCXX_EXTENSIONS OFF)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PBFILER_BUILD_TESTS "Build pbFiler tests" ON)
option(PBFILER_BUILD_BENCHMARKS "Build the read-only performance benchmark" OFF)

if(MSVC)
    add_compile_options(/utf-8 /permissive- /Zc:__cplusplus)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/slint/lib/cmake/Slint/SlintConfig.cmake")
    list(PREPEND CMAKE_PREFIX_PATH "${CMAKE_CURRENT_SOURCE_DIR}/third_party/slint")
endif()
find_package(Slint 1.18.1 REQUIRED)

set(PBFILER_PCRE2_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pcre2")
if(NOT EXISTS "${PBFILER_PCRE2_SOURCE_DIR}/CMakeLists.txt"
   OR NOT EXISTS "${PBFILER_PCRE2_SOURCE_DIR}/src/pcre2.h.generic")
    message(FATAL_ERROR
        "PCRE2 10.47 sources are missing from third_party/pcre2. See docs/build.md.")
endif()
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build shared libraries" FORCE)
set(BUILD_STATIC_LIBS ON CACHE BOOL "Build static libraries" FORCE)
set(PCRE2_BUILD_PCRE2_8 ON CACHE BOOL "Build PCRE2 8-bit" FORCE)
set(PCRE2_BUILD_PCRE2_16 OFF CACHE BOOL "Build PCRE2 16-bit" FORCE)
set(PCRE2_BUILD_PCRE2_32 OFF CACHE BOOL "Build PCRE2 32-bit" FORCE)
set(PCRE2_BUILD_PCRE2GREP OFF CACHE BOOL "Build pcre2grep" FORCE)
set(PCRE2_BUILD_TESTS OFF CACHE BOOL "Build PCRE2 tests" FORCE)
set(PCRE2_SUPPORT_JIT OFF CACHE BOOL "Build PCRE2 JIT" FORCE)
set(PCRE2GREP_SUPPORT_JIT OFF CACHE BOOL "Build pcre2grep JIT" FORCE)
set(PCRE2_SUPPORT_UNICODE ON CACHE BOOL "Build PCRE2 Unicode support" FORCE)
set(PCRE2_MAX_VARLOOKBEHIND "255" CACHE STRING
    "Maximum variable-length lookbehind in characters" FORCE)
set(PCRE2_SHOW_REPORT OFF CACHE BOOL "Show PCRE2 configuration report" FORCE)
add_subdirectory(third_party/pcre2 EXCLUDE_FROM_ALL)

set(PBFILER_LUA_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua/src")
if(NOT EXISTS "${PBFILER_LUA_SOURCE_DIR}/lua.h"
   OR NOT EXISTS "${PBFILER_LUA_SOURCE_DIR}/lapi.c")
    message(FATAL_ERROR
        "Lua 5.4.8 sources are missing from third_party/lua. See docs/build.md.")
endif()
add_library(pbfiler_lua STATIC
    ${PBFILER_LUA_SOURCE_DIR}/lapi.c
    ${PBFILER_LUA_SOURCE_DIR}/lcode.c
    ${PBFILER_LUA_SOURCE_DIR}/lctype.c
    ${PBFILER_LUA_SOURCE_DIR}/ldebug.c
    ${PBFILER_LUA_SOURCE_DIR}/ldo.c
    ${PBFILER_LUA_SOURCE_DIR}/ldump.c
    ${PBFILER_LUA_SOURCE_DIR}/lfunc.c
    ${PBFILER_LUA_SOURCE_DIR}/lgc.c
    ${PBFILER_LUA_SOURCE_DIR}/llex.c
    ${PBFILER_LUA_SOURCE_DIR}/lmem.c
    ${PBFILER_LUA_SOURCE_DIR}/lobject.c
    ${PBFILER_LUA_SOURCE_DIR}/lopcodes.c
    ${PBFILER_LUA_SOURCE_DIR}/lparser.c
    ${PBFILER_LUA_SOURCE_DIR}/lstate.c
    ${PBFILER_LUA_SOURCE_DIR}/lstring.c
    ${PBFILER_LUA_SOURCE_DIR}/ltable.c
    ${PBFILER_LUA_SOURCE_DIR}/ltm.c
    ${PBFILER_LUA_SOURCE_DIR}/lundump.c
    ${PBFILER_LUA_SOURCE_DIR}/lvm.c
    ${PBFILER_LUA_SOURCE_DIR}/lzio.c
    ${PBFILER_LUA_SOURCE_DIR}/lauxlib.c
    ${PBFILER_LUA_SOURCE_DIR}/lbaselib.c
    ${PBFILER_LUA_SOURCE_DIR}/lcorolib.c
    ${PBFILER_LUA_SOURCE_DIR}/ldblib.c
    ${PBFILER_LUA_SOURCE_DIR}/liolib.c
    ${PBFILER_LUA_SOURCE_DIR}/lmathlib.c
    ${PBFILER_LUA_SOURCE_DIR}/loadlib.c
    ${PBFILER_LUA_SOURCE_DIR}/loslib.c
    ${PBFILER_LUA_SOURCE_DIR}/lstrlib.c
    ${PBFILER_LUA_SOURCE_DIR}/ltablib.c
    ${PBFILER_LUA_SOURCE_DIR}/lutf8lib.c
    ${PBFILER_LUA_SOURCE_DIR}/linit.c
)
target_include_directories(pbfiler_lua PUBLIC "${PBFILER_LUA_SOURCE_DIR}")
if(APPLE)
    target_compile_definitions(pbfiler_lua PRIVATE LUA_USE_MACOSX)
    target_link_libraries(pbfiler_lua PUBLIC ${CMAKE_DL_LIBS})
endif()

set(PBFILER_QUICKJS_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/quickjs")
if(NOT EXISTS "${PBFILER_QUICKJS_SOURCE_DIR}/quickjs.h"
   OR NOT EXISTS "${PBFILER_QUICKJS_SOURCE_DIR}/quickjs.c")
    message(FATAL_ERROR
        "QuickJS-NG 0.15.1 sources are missing from third_party/quickjs. See docs/build.md.")
endif()
find_package(Threads REQUIRED)
add_library(pbfiler_quickjs STATIC
    ${PBFILER_QUICKJS_SOURCE_DIR}/quickjs.c
    ${PBFILER_QUICKJS_SOURCE_DIR}/dtoa.c
    ${PBFILER_QUICKJS_SOURCE_DIR}/libregexp.c
    ${PBFILER_QUICKJS_SOURCE_DIR}/libunicode.c
)
set_target_properties(pbfiler_quickjs PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS ON
)
target_include_directories(pbfiler_quickjs PUBLIC "${PBFILER_QUICKJS_SOURCE_DIR}")
target_compile_definitions(pbfiler_quickjs PRIVATE QUICKJS_NG_BUILD _GNU_SOURCE)
if(WIN32)
    target_compile_definitions(pbfiler_quickjs PRIVATE
        WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0601)
endif()
if(MSVC)
    target_compile_options(pbfiler_quickjs PRIVATE
        /J /experimental:c11atomics /wd4098)
else()
    target_compile_options(pbfiler_quickjs PRIVATE -funsigned-char)
endif()
target_link_libraries(pbfiler_quickjs PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
if(NOT WIN32)
    find_library(PBFILER_MATH_LIBRARY m)
    if(PBFILER_MATH_LIBRARY)
        target_link_libraries(pbfiler_quickjs PUBLIC ${PBFILER_MATH_LIBRARY})
    endif()
endif()

add_library(pbfiler_core STATIC
    src/core/path.cpp
    src/core/scan_worker.cpp
    src/core/directory_size_worker.cpp
    src/core/thumbnail_worker.cpp
    src/core/latest_task_worker.cpp
    src/core/settings.cpp
    src/core/update_metadata.cpp
    src/core/update_apply.cpp
    src/core/bookmark_exchange.cpp
    src/core/bundled_icon_catalog.cpp
    src/core/icon_library.cpp
    src/core/theme.cpp
    src/core/i18n.cpp
    src/core/key_bindings.cpp
    src/model/file_list_model.cpp
    src/model/pane_model.cpp
    src/ops/file_ops.cpp
    src/ops/file_history.cpp
    src/ops/search_engine.cpp
    src/ops/rename_engine.cpp
    src/ops/grep_engine.cpp
    src/script/object_model.cpp
    src/script/script_host.cpp
    src/script/macro_registry.cpp
    src/script/python_locator.cpp
    src/script/engine_lua.cpp
    src/script/engine_qjs.cpp
    src/script/engine_python.cpp
    src/platform/file_access.cpp
    src/platform/platform_actions.cpp
)
target_include_directories(pbfiler_core
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann/include"
        "${PBFILER_LUA_SOURCE_DIR}"
)
target_compile_definitions(pbfiler_core PRIVATE
    PBFILER_VERSION="${PROJECT_VERSION}"
)
target_link_libraries(pbfiler_core PRIVATE
    pcre2-8-static pbfiler_lua pbfiler_quickjs)

if(WIN32)
    target_sources(pbfiler_core PRIVATE
        src/platform/win/windows_platform.cpp
        src/platform/win/long_path_transfer.cpp
        src/platform/win/windows_thumbnail_provider.cpp
        src/platform/win/windows_fs_watcher.cpp
        src/platform/win/windows_python_runtime.cpp
        src/platform/win/windows_file_drag_drop.cpp
        src/platform/win/shell_namespace.cpp
    )
    target_link_libraries(pbfiler_core PUBLIC
        rstrtmgr shell32 comctl32 ole32 shlwapi propsys gdi32 advapi32 uxtheme shcore user32 netapi32 mpr windowscodecs bcrypt wintrust version)
elseif(APPLE)
    target_sources(pbfiler_core PRIVATE
        src/platform/mac/macos_platform.mm
        src/platform/mac/macos_thumbnail_provider.mm
        src/platform/mac/macos_fs_watcher.mm
        src/platform/mac/macos_python_runtime.cpp
        src/platform/mac/macos_file_drag_drop.mm
        src/platform/mac/application_events.mm
    )
    target_compile_options(pbfiler_core PRIVATE
        "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
    find_library(PBFILER_APPKIT_FRAMEWORK AppKit REQUIRED)
    find_library(PBFILER_COREGRAPHICS_FRAMEWORK CoreGraphics REQUIRED)
    find_library(PBFILER_CORESERVICES_FRAMEWORK CoreServices REQUIRED)
    find_library(PBFILER_FOUNDATION_FRAMEWORK Foundation REQUIRED)
    find_library(PBFILER_NETFS_FRAMEWORK NetFS REQUIRED)
    find_library(PBFILER_QUICKLOOK_FRAMEWORK QuickLookThumbnailing REQUIRED)
    find_library(PBFILER_IMAGEIO_FRAMEWORK ImageIO REQUIRED)
    find_library(PBFILER_UNIFORMTYPES_FRAMEWORK UniformTypeIdentifiers REQUIRED)
    find_library(PBFILER_APPLICATIONSERVICES_FRAMEWORK ApplicationServices REQUIRED)
    add_library(pbfiler_finder_bridge STATIC
        src/platform/mac/finder_bridge_policy.cpp
        src/platform/mac/finder_bridge_service.mm
        src/platform/mac/finder_bridge_agent.mm)
    target_include_directories(pbfiler_finder_bridge PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_options(pbfiler_finder_bridge PRIVATE
        "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
    target_link_libraries(pbfiler_finder_bridge PUBLIC
        ${PBFILER_APPKIT_FRAMEWORK} ${PBFILER_APPLICATIONSERVICES_FRAMEWORK}
        ${PBFILER_UNIFORMTYPES_FRAMEWORK})
    target_link_libraries(pbfiler_core PUBLIC pbfiler_finder_bridge)
    add_executable(pbFilerFinderBridge MACOSX_BUNDLE src/platform/mac/finder_bridge_main.mm)
    target_compile_options(pbFilerFinderBridge PRIVATE -fobjc-arc)
    target_link_libraries(pbFilerFinderBridge PRIVATE pbfiler_finder_bridge)
    set_target_properties(pbFilerFinderBridge PROPERTIES
        MACOSX_BUNDLE_BUNDLE_NAME "pbFiler Finder Integration"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.pbtechlab.pbFiler.finderbridge"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/resources/macos/FinderBridge-Info.plist.in"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/finder-helper")
    target_link_libraries(pbfiler_core PUBLIC
        ${PBFILER_APPKIT_FRAMEWORK}
        ${PBFILER_COREGRAPHICS_FRAMEWORK}
        ${PBFILER_CORESERVICES_FRAMEWORK}
        ${PBFILER_FOUNDATION_FRAMEWORK}
        ${PBFILER_NETFS_FRAMEWORK}
        ${PBFILER_QUICKLOOK_FRAMEWORK}
        ${PBFILER_IMAGEIO_FRAMEWORK}
        ${PBFILER_UNIFORMTYPES_FRAMEWORK}
    )
else()
    target_sources(pbfiler_core PRIVATE
        src/platform/mac/macos_platform.cpp
        src/platform/mac/macos_thumbnail_provider.cpp
        src/platform/mac/macos_fs_watcher.cpp
        src/platform/mac/macos_python_runtime.cpp
        src/platform/mac/macos_file_drag_drop.cpp
    )
endif()

add_executable(pbFiler WIN32
    src/ui/app_controller.cpp
)
add_executable(pbFilerUpdater src/update/updater_main.cpp)
set_target_properties(pbFilerUpdater PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_dependencies(pbFiler pbFilerUpdater)
target_compile_definitions(pbFiler PRIVATE
    PBFILER_VERSION="${PROJECT_VERSION}"
)
if(WIN32)
    configure_file(resources/windows/version.rc.in "${CMAKE_CURRENT_BINARY_DIR}/version.rc" @ONLY)
    target_sources(pbFiler PRIVATE
        src/platform/win/windows_main.cpp
        resources/windows/long_paths.manifest
        resources/app_icon/pbfiler.rc
        "${CMAKE_CURRENT_BINARY_DIR}/version.rc"
    )
elseif(APPLE)
    target_sources(pbFiler PRIVATE
        src/platform/mac/macos_main.mm
        resources/app_icon/pbfiler.icns
    )
    set_source_files_properties(resources/app_icon/pbfiler.icns PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources")
else()
    target_sources(pbFiler PRIVATE src/platform/mac/macos_main.cpp)
endif()
target_include_directories(pbFiler PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann/include"
)
target_link_libraries(pbFiler PRIVATE
    pbfiler_core
    Slint::Slint
)
if(WIN32)
    target_link_libraries(pbFiler PRIVATE comctl32 oleaut32 uuid version)
    target_link_libraries(pbFilerUpdater PRIVATE shell32 version)
endif()
if(MSVC)
    target_link_options(pbFiler PRIVATE /STACK:8388608)
elseif(WIN32)
    target_link_options(pbFiler PRIVATE -Wl,--stack,8388608)
endif()

set_property(TARGET pbFiler PROPERTY SLINT_EMBED_RESOURCES embed-files)
slint_target_sources(pbFiler ui/app.slint)

set_target_properties(pbFiler PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:pbFiler>"
)
if(APPLE)
    add_dependencies(pbFiler pbFilerFinderBridge)
    set_target_properties(pbFiler PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_BUNDLE_NAME "pbFiler"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.pbtechlab.pbFiler"
        MACOSX_BUNDLE_ICON_FILE "pbfiler.icns"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/resources/macos/Info.plist.in"
        BUILD_RPATH "@executable_path/../Frameworks"
        INSTALL_RPATH "@executable_path/../Frameworks"
    )
    add_custom_command(TARGET pbFiler POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_BUNDLE_CONTENT_DIR:pbFiler>/Helpers"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:pbFilerUpdater>
                "$<TARGET_BUNDLE_CONTENT_DIR:pbFiler>/Helpers/pbFilerUpdater"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "$<TARGET_BUNDLE_DIR:pbFilerFinderBridge>"
                "$<TARGET_BUNDLE_CONTENT_DIR:pbFiler>/Helpers/pbFilerFinderBridge.app")
endif()

if(APPLE)
    set(PBFILER_RUNTIME_LIBRARY_DIRECTORY
        "$<TARGET_BUNDLE_CONTENT_DIR:pbFiler>/Frameworks")
    set(PBFILER_RUNTIME_DATA_DIRECTORY
        "$<TARGET_BUNDLE_CONTENT_DIR:pbFiler>/Resources")
else()
    set(PBFILER_RUNTIME_LIBRARY_DIRECTORY "$<TARGET_FILE_DIR:pbFiler>")
    set(PBFILER_RUNTIME_DATA_DIRECTORY "$<TARGET_FILE_DIR:pbFiler>")
endif()
# Stamp the offline references with the same version as the executable.
set(PBFILER_MACRO_HELP_FILES)
foreach(page IN ITEMS macro-api.html macro-api.ja.html)
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/docs/${page}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
    file(READ "${source}" html)
    string(REPLACE "<!-- pbFiler version -->" "<span>pbFiler ${PROJECT_VERSION}</span> &middot; "
        html "${html}")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/macro-help/${page}")
    file(CONFIGURE OUTPUT "${output}" CONTENT "${html}" @ONLY)
    list(APPEND PBFILER_MACRO_HELP_FILES "${output}")
endforeach()
add_custom_target(pbfiler_docs
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/docs" "${PBFILER_RUNTIME_DATA_DIRECTORY}/docs"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${PBFILER_MACRO_HELP_FILES} "${PBFILER_RUNTIME_DATA_DIRECTORY}/docs"
    VERBATIM)
add_dependencies(pbFiler pbfiler_docs)
add_custom_command(TARGET pbFiler POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "${PBFILER_RUNTIME_LIBRARY_DIRECTORY}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:slint_cpp-shared>
            "${PBFILER_RUNTIME_LIBRARY_DIRECTORY}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/themes" "${PBFILER_RUNTIME_DATA_DIRECTORY}/themes"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/lang" "${PBFILER_RUNTIME_DATA_DIRECTORY}/lang"
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "${PBFILER_RUNTIME_DATA_DIRECTORY}/resources/material-icon-theme"
            "${PBFILER_RUNTIME_DATA_DIRECTORY}/resources/openmoji"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/material-icon-theme/catalog.json"
            "${PBFILER_RUNTIME_DATA_DIRECTORY}/resources/material-icon-theme"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/openmoji/catalog.json"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/openmoji/NOTICE.txt"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/openmoji/AUTHORS.json"
            "${PBFILER_RUNTIME_DATA_DIRECTORY}/resources/openmoji"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/macros" "${PBFILER_RUNTIME_DATA_DIRECTORY}/macros"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/licenses" "${PBFILER_RUNTIME_DATA_DIRECTORY}/licenses"
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "${PBFILER_RUNTIME_DATA_DIRECTORY}/resources/app_icon"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/app_icon/pbfiler.png"
            "${PBFILER_RUNTIME_DATA_DIRECTORY}/resources/app_icon/pbfiler.png"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/README.md" "${PBFILER_RUNTIME_DATA_DIRECTORY}/README.md"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/README.ja.md" "${PBFILER_RUNTIME_DATA_DIRECTORY}/README.ja.md"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "${PBFILER_RUNTIME_DATA_DIRECTORY}/LICENSE"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/THIRD-PARTY-LICENSES.md" "${PBFILER_RUNTIME_DATA_DIRECTORY}/THIRD-PARTY-LICENSES.md"
)

include(CTest)
if(APPLE)
    # User-facing deployment must retain the installed application's privacy
    # identity. The plain build/install targets also serve isolated QA/staging.
    add_custom_target(install-local-macos
        COMMAND /bin/bash "${CMAKE_CURRENT_SOURCE_DIR}/tools/install_macos_local.sh"
            --sign "$<TARGET_BUNDLE_DIR:pbFiler>"
        DEPENDS pbFiler pbFilerUpdater
        USES_TERMINAL
        VERBATIM
    )
endif()
if(PBFILER_BUILD_BENCHMARKS)
    add_executable(pbfiler_benchmark tools/benchmark.cpp)
    target_link_libraries(pbfiler_benchmark PRIVATE pbfiler_core)
endif()
if(BUILD_TESTING AND PBFILER_BUILD_TESTS)
    add_executable(pbfiler_updater_tests tests/test_updater.cpp)
    add_dependencies(pbfiler_updater_tests pbFilerUpdater pbFiler)
    add_test(NAME pbfiler_updater COMMAND pbfiler_updater_tests
        $<TARGET_FILE:pbFilerUpdater> $<TARGET_FILE:pbFiler> ${PROJECT_VERSION})
    set_tests_properties(pbfiler_updater PROPERTIES TIMEOUT 45)
    add_executable(pbfiler_update_metadata_tests tests/test_update_metadata.cpp)
    target_link_libraries(pbfiler_update_metadata_tests PRIVATE pbfiler_core)
    add_test(NAME pbfiler_update_metadata COMMAND pbfiler_update_metadata_tests)
    add_executable(pbfiler_history_tests tests/test_file_history.cpp)
    target_link_libraries(pbfiler_history_tests PRIVATE pbfiler_core)
    add_test(NAME pbfiler_file_history COMMAND pbfiler_history_tests)
    set_tests_properties(pbfiler_file_history PROPERTIES TIMEOUT 60)
    add_executable(pbfiler_tests tests/test_core.cpp)
    target_link_libraries(pbfiler_tests PRIVATE pbfiler_core)
    target_include_directories(pbfiler_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann/include"
    )
    target_compile_definitions(pbfiler_tests PRIVATE
        PBFILER_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    add_test(NAME pbfiler_core COMMAND pbfiler_tests)

    add_executable(pbfiler_bookmark_tests tests/test_bookmark_exchange.cpp)
    target_link_libraries(pbfiler_bookmark_tests PRIVATE pbfiler_core)
    target_include_directories(pbfiler_bookmark_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann/include")
    add_test(NAME pbfiler_bookmarks COMMAND pbfiler_bookmark_tests)
    set_tests_properties(pbfiler_bookmarks PROPERTIES TIMEOUT 30)

    add_executable(pbfiler_icon_library_tests tests/test_icon_library.cpp)
    target_link_libraries(pbfiler_icon_library_tests PRIVATE pbfiler_core)
    add_test(NAME pbfiler_icon_libraries COMMAND pbfiler_icon_library_tests "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(pbfiler_icon_libraries PROPERTIES TIMEOUT 15)

    add_executable(pbfiler_advanced_tests tests/test_advanced.cpp)
    target_link_libraries(pbfiler_advanced_tests PRIVATE pbfiler_core)
    target_include_directories(pbfiler_advanced_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    add_test(NAME pbfiler_advanced COMMAND pbfiler_advanced_tests)
    add_executable(pbfiler_marquee_tests tests/test_marquee_selection.cpp)
    target_link_libraries(pbfiler_marquee_tests PRIVATE pbfiler_core Slint::Slint)
    slint_target_sources(pbfiler_marquee_tests tests/ui/marquee.slint)
    if(APPLE)
        set_target_properties(pbfiler_marquee_tests PROPERTIES BUILD_RPATH "@loader_path")
    endif()
    add_custom_command(TARGET pbfiler_marquee_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:slint_cpp-shared> "$<TARGET_FILE_DIR:pbfiler_marquee_tests>")
    add_test(NAME pbfiler_marquee_geometry COMMAND pbfiler_marquee_tests)
    set_tests_properties(pbfiler_marquee_geometry PROPERTIES TIMEOUT 30)
    if(WIN32)
        add_executable(pbfiler_drop_recorder WIN32 tests/drop_recorder.cpp)
        # Exercise the explicit extended-path handling even without process opt-in.
        add_executable(pbfiler_file_access_tests tests/test_windows_file_access.cpp)
        target_link_libraries(pbfiler_file_access_tests PRIVATE pbfiler_core)
        add_test(NAME pbfiler_file_access COMMAND pbfiler_file_access_tests)
        add_test(NAME pbfiler_file_access_cascade COMMAND pbfiler_file_access_tests --cascade)
        set_tests_properties(pbfiler_file_access pbfiler_file_access_cascade PROPERTIES TIMEOUT 45)
        add_executable(pbfiler_long_path_tests tests/test_windows_long_paths.cpp)
        target_link_libraries(pbfiler_long_path_tests PRIVATE pbfiler_core)
        add_test(NAME pbfiler_long_paths COMMAND pbfiler_long_path_tests)
        set_tests_properties(pbfiler_long_paths PROPERTIES TIMEOUT 45)
        add_executable(pbfiler_shell_namespace_tests tests/test_shell_namespace.cpp)
        target_link_libraries(pbfiler_shell_namespace_tests PRIVATE pbfiler_core)
        add_test(NAME pbfiler_shell_namespace COMMAND pbfiler_shell_namespace_tests)
        set_tests_properties(pbfiler_shell_namespace PROPERTIES TIMEOUT 30)
        target_link_libraries(pbfiler_drop_recorder PRIVATE shell32)
        add_executable(pbfiler_file_drop_tests tests/test_windows_file_drop.cpp)
        target_link_libraries(pbfiler_file_drop_tests PRIVATE pbfiler_core)
        add_dependencies(pbfiler_file_drop_tests pbfiler_drop_recorder)
        add_test(NAME pbfiler_file_drop COMMAND pbfiler_file_drop_tests $<TARGET_FILE:pbfiler_drop_recorder>)
        set_tests_properties(pbfiler_file_drop PROPERTIES TIMEOUT 45)
        add_executable(pbfiler_default_filer_tests tests/test_default_filer.cpp)
        target_include_directories(pbfiler_default_filer_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(pbfiler_default_filer_tests PRIVATE advapi32 shell32 ole32)
        add_test(NAME pbfiler_default_filer COMMAND pbfiler_default_filer_tests)
        add_executable(pbfiler_window_tests tests/test_windows_message_filter.cpp)
        target_include_directories(pbfiler_window_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(pbfiler_window_tests PRIVATE comctl32 ole32 uuid user32 gdi32)
        add_test(NAME pbfiler_window_messages COMMAND pbfiler_window_tests)
        set_tests_properties(pbfiler_window_messages PROPERTIES TIMEOUT 20)
        add_executable(pbfiler_shell_window_tests tests/test_shell_window.cpp)
        target_include_directories(pbfiler_shell_window_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(pbfiler_shell_window_tests PRIVATE shell32 ole32 oleaut32 uuid user32 propsys)
        add_test(NAME pbfiler_shell_window COMMAND pbfiler_shell_window_tests)
        set_tests_properties(pbfiler_shell_window PROPERTIES TIMEOUT 20)
    endif()
    if(APPLE)
        add_executable(pbfiler_finder_bridge_policy_tests tests/test_finder_bridge_policy.cpp)
        target_link_libraries(pbfiler_finder_bridge_policy_tests PRIVATE pbfiler_finder_bridge)
        add_test(NAME pbfiler_finder_bridge_policy COMMAND pbfiler_finder_bridge_policy_tests)
        add_executable(pbfiler_finder_bridge_ipc_tests tests/test_finder_bridge_ipc.mm)
        target_compile_options(pbfiler_finder_bridge_ipc_tests PRIVATE -fobjc-arc)
        target_link_libraries(pbfiler_finder_bridge_ipc_tests PRIVATE pbfiler_finder_bridge)
        add_test(NAME pbfiler_finder_bridge_ipc COMMAND pbfiler_finder_bridge_ipc_tests)
        set_tests_properties(pbfiler_finder_bridge_policy pbfiler_finder_bridge_ipc PROPERTIES TIMEOUT 30)
        add_test(NAME pbfiler_finder_bridge_controller
            COMMAND /bin/bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_macos_finder_bridge.sh"
                $<TARGET_FILE:pbFiler> $<TARGET_FILE:pbfiler_finder_bridge_ipc_tests>)
        set_tests_properties(pbfiler_finder_bridge_controller PROPERTIES TIMEOUT 45)
        add_executable(pbfiler_macos_tests tests/test_macos_platform.mm)
        target_compile_options(pbfiler_macos_tests PRIVATE -fobjc-arc)
        target_link_libraries(pbfiler_macos_tests PRIVATE pbfiler_core)
        add_test(NAME pbfiler_macos_platform COMMAND pbfiler_macos_tests)
        set_tests_properties(pbfiler_macos_platform PROPERTIES TIMEOUT 30)
        add_executable(pbfiler_macos_file_management_tests tests/test_macos_file_management.mm)
        target_compile_options(pbfiler_macos_file_management_tests PRIVATE -fobjc-arc)
        target_link_libraries(pbfiler_macos_file_management_tests PRIVATE pbfiler_core)
        add_test(NAME pbfiler_macos_file_management COMMAND pbfiler_macos_file_management_tests)
        set_tests_properties(pbfiler_macos_file_management PROPERTIES TIMEOUT 60)
        add_test(NAME pbfiler_macos_controller
            COMMAND ${CMAKE_COMMAND} -DPBFILER_APP=$<TARGET_FILE:pbFiler>
                -DPBFILER_QA_DIRECTORY=${CMAKE_BINARY_DIR}/test-output/controller
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_macos_controller.cmake)
        set_tests_properties(pbfiler_macos_controller PROPERTIES TIMEOUT 40)
        add_test(NAME pbfiler_macos_identity_guard
            COMMAND /bin/bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_macos_identity_guard.sh")
        set_tests_properties(pbfiler_macos_identity_guard PROPERTIES TIMEOUT 30)
    endif()
endif()

install(TARGETS pbFiler
    BUNDLE DESTINATION .
    RUNTIME DESTINATION .)
if(APPLE)
    install(TARGETS pbFilerUpdater RUNTIME DESTINATION "pbFiler.app/Contents/Helpers")
else()
    install(TARGETS pbFilerUpdater RUNTIME DESTINATION .)
endif()
if(WIN32)
    install(FILES "$<TARGET_FILE:slint_cpp-shared>" DESTINATION .)
endif()
if(APPLE)
    set(PBFILER_INSTALL_DATA_DIRECTORY "pbFiler.app/Contents/Resources")
    install(FILES "$<TARGET_FILE:slint_cpp-shared>" DESTINATION "pbFiler.app/Contents/Frameworks")
    get_filename_component(PBFILER_SLINT_SDK_ROOT "${Slint_DIR}/../../.." ABSOLUTE)
    if(EXISTS "${PBFILER_SLINT_SDK_ROOT}/licenses")
        install(DIRECTORY "${PBFILER_SLINT_SDK_ROOT}/licenses/"
                DESTINATION "${PBFILER_INSTALL_DATA_DIRECTORY}/licenses/slint-sdk")
    endif()
else()
    set(PBFILER_INSTALL_DATA_DIRECTORY ".")
endif()
install(DIRECTORY themes lang macros licenses docs DESTINATION "${PBFILER_INSTALL_DATA_DIRECTORY}"
    PATTERN "macro-api*.html" EXCLUDE)
install(FILES ${PBFILER_MACRO_HELP_FILES} DESTINATION "${PBFILER_INSTALL_DATA_DIRECTORY}/docs")
install(FILES resources/app_icon/pbfiler.png DESTINATION "${PBFILER_INSTALL_DATA_DIRECTORY}/resources/app_icon")
install(DIRECTORY resources/material-icon-theme resources/openmoji DESTINATION "${PBFILER_INSTALL_DATA_DIRECTORY}/resources"
    PATTERN "icons" EXCLUDE)
install(FILES README.md README.ja.md LICENSE THIRD-PARTY-LICENSES.md DESTINATION "${PBFILER_INSTALL_DATA_DIRECTORY}")

if(WIN32)
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_DESTINATION .)
    include(InstallRequiredSystemLibraries)
    set(CPACK_GENERATOR ZIP)
    set(CPACK_PACKAGE_DIRECTORY "${CMAKE_BINARY_DIR}/dist")
    set(CPACK_PACKAGE_FILE_NAME "pbFiler-${PROJECT_VERSION}-win-x64")
    set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY OFF)
    set(CPACK_PRE_BUILD_SCRIPTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/windows/mark_portable.cmake")
    include(CPack)
endif()
