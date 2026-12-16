cmake_minimum_required(VERSION 3.24)
project(XenosAI LANGUAGES CXX)

enable_language(C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT WIN32)
    message(FATAL_ERROR "XenosAI is a native Windows 11 x64 application and must be built on Windows.")
endif()

if(NOT MSVC)
    message(FATAL_ERROR "XenosAI must be compiled with MSVC (Visual Studio 2022 x64 toolchain).")
endif()

include(FetchContent)

set(OPENSSL_USE_STATIC_LIBS TRUE)
find_package(OpenSSL REQUIRED)

# -----------------------------------------------------------------------------
# Dependencies
# -----------------------------------------------------------------------------
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.9b-docking
    GIT_SHALLOW TRUE
)

FetchContent_Declare(
    implot
    GIT_REPOSITORY https://github.com/epezent/implot.git
    GIT_TAG v0.17
    GIT_SHALLOW TRUE
)

FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.11.3
    GIT_SHALLOW TRUE
)

FetchContent_Declare(
    sqlite3
    URL https://www.sqlite.org/2024/sqlite-amalgamation-3460100.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# IXWebSocket TLS is configured to use OpenSSL (not MbedTLS).
set(USE_TLS ON CACHE BOOL "" FORCE)
set(USE_OPEN_SSL ON CACHE BOOL "" FORCE)
set(USE_MBED_TLS OFF CACHE BOOL "" FORCE)
set(USE_LIBRE_SSL OFF CACHE BOOL "" FORCE)
set(USE_SECURE_TRANSPORT OFF CACHE BOOL "" FORCE)
set(USE_NETWORK_FRAMEWORK OFF CACHE BOOL "" FORCE)
set(USE_ZLIB OFF CACHE BOOL "" FORCE)
set(USE_TEST OFF CACHE BOOL "" FORCE)
set(USE_WS OFF CACHE BOOL "" FORCE)
set(USE_ASYNC_DNS ON CACHE BOOL "" FORCE)
set(IXWEBSOCKET_INSTALL OFF CACHE BOOL "" FORCE)
set(IXWEBSOCKET_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_DEMO OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    ixwebsocket
    GIT_REPOSITORY https://github.com/machinezone/IXWebSocket.git
    GIT_TAG v11.4.5
    GIT_SHALLOW TRUE
)

set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(imgui implot nlohmann_json sqlite3 ixwebsocket)

# -----------------------------------------------------------------------------
# Dear ImGui (docking branch)
# -----------------------------------------------------------------------------
add_library(xenos_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(xenos_imgui PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)
target_compile_definitions(xenos_imgui PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(xenos_imgui PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8 /MP>)

# -----------------------------------------------------------------------------
# ImPlot
# -----------------------------------------------------------------------------
add_library(xenos_implot STATIC
    ${implot_SOURCE_DIR}/implot.cpp
    ${implot_SOURCE_DIR}/implot_items.cpp
)
target_include_directories(xenos_implot PUBLIC ${implot_SOURCE_DIR})
target_link_libraries(xenos_implot PUBLIC xenos_imgui)
target_compile_options(xenos_implot PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8 /MP>)

# -----------------------------------------------------------------------------
# SQLite 3 amalgamation
# -----------------------------------------------------------------------------
set(XENOSAI_SQLITE_DIR "${sqlite3_SOURCE_DIR}")
if(NOT EXISTS "${XENOSAI_SQLITE_DIR}/sqlite3.c")
    file(GLOB _xenosai_sqlite_candidates "${sqlite3_SOURCE_DIR}/*/sqlite3.c")
    if(_xenosai_sqlite_candidates)
        list(GET _xenosai_sqlite_candidates 0 _xenosai_sqlite_c_file)
        get_filename_component(XENOSAI_SQLITE_DIR "${_xenosai_sqlite_c_file}" DIRECTORY)
    endif()
endif()
if(NOT EXISTS "${XENOSAI_SQLITE_DIR}/sqlite3.c")
    message(FATAL_ERROR "SQLite amalgamation was not found under ${sqlite3_SOURCE_DIR}.")
endif()

add_library(xenos_sqlite3 STATIC ${XENOSAI_SQLITE_DIR}/sqlite3.c)
target_include_directories(xenos_sqlite3 PUBLIC ${XENOSAI_SQLITE_DIR})
target_compile_definitions(xenos_sqlite3 PRIVATE
    SQLITE_THREADSAFE=1
    SQLITE_DQS=0
    SQLITE_DEFAULT_MEMSTATUS=0
    SQLITE_OMIT_DEPRECATED
    SQLITE_OMIT_LOAD_EXTENSION
)
target_compile_options(xenos_sqlite3 PRIVATE $<$<C_COMPILER_ID:MSVC>:/w /MP>)
add_library(SQLite::SQLite3 ALIAS xenos_sqlite3)

# -----------------------------------------------------------------------------
# Build-time icon generator (same GDI+ generator as the runtime, no helper scripts)
# Generates resources/xenosai.ico before the .rc file is compiled.
# -----------------------------------------------------------------------------
add_executable(xenosai_icon_gen src/app/IconAndShortcut.cpp)
target_include_directories(xenosai_icon_gen PRIVATE src resources)
target_compile_definitions(xenosai_icon_gen PRIVATE
    XENOSAI_BUILD_ICON_TOOL
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
)
target_compile_options(xenosai_icon_gen PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8 /MP>)
target_link_libraries(xenosai_icon_gen PRIVATE gdiplus ole32 shell32 user32 gdi32 uuid)

set(XENOSAI_GENERATED_ICON "${CMAKE_CURRENT_SOURCE_DIR}/resources/xenosai.ico")
add_custom_command(
    OUTPUT "${XENOSAI_GENERATED_ICON}"
    COMMAND $<TARGET_FILE:xenosai_icon_gen> "${XENOSAI_GENERATED_ICON}"
    DEPENDS xenosai_icon_gen
    COMMENT "Generating multi-resolution XenosAI icon via GDI+"
    VERBATIM
)
add_custom_target(xenosai_icon ALL DEPENDS "${XENOSAI_GENERATED_ICON}")

# -----------------------------------------------------------------------------
# XenosAI application
# -----------------------------------------------------------------------------
set(XENOSAI_SOURCES
    src/main.cpp
    src/app/AppState.hpp
    src/app/ThemeEngine.hpp
    src/app/ThemeEngine.cpp
    src/app/IconAndShortcut.hpp
    src/app/IconAndShortcut.cpp
    src/security/DpapiVault.hpp
    src/security/DpapiVault.cpp
    src/security/KalshiSigner.hpp
    src/security/KalshiSigner.cpp
    src/net/KalshiClient.hpp
    src/net/KalshiClient.cpp
    src/net/CryptoWsClient.hpp
    src/net/CryptoWsClient.cpp
    src/storage/Database.hpp
    src/storage/Database.cpp
    src/engine/CandleAggregator.hpp
    src/engine/CandleAggregator.cpp
    src/engine/ChartAnalytics.hpp
    src/engine/ChartAnalytics.cpp
    src/engine/QuantEngine.hpp
    src/engine/QuantEngine.cpp
    src/engine/SmartScanner.hpp
    src/engine/SmartScanner.cpp
    src/engine/OrderGuard.hpp
    src/engine/OrderGuard.cpp
    src/ui/MainWindow.hpp
    src/ui/MainWindow.cpp
    src/ui/ChartView.hpp
    src/ui/ChartView.cpp
    src/ui/CoachPanel.hpp
    src/ui/CoachPanel.cpp
    src/ui/StatsView.hpp
    src/ui/StatsView.cpp
    src/ui/SetupWizard.hpp
    src/ui/SetupWizard.cpp
    resources/xenosai.rc
    resources/resource.h
)

add_executable(XenosAI WIN32 ${XENOSAI_SOURCES})
add_dependencies(XenosAI xenosai_icon_gen xenosai_icon)
set_source_files_properties(resources/xenosai.rc PROPERTIES
    OBJECT_DEPENDS "${XENOSAI_GENERATED_ICON}"
)

target_include_directories(XenosAI PRIVATE
    src
    resources
)

target_compile_definitions(XenosAI PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
)

target_compile_options(XenosAI PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /permissive- /Zc:__cplusplus /MP /utf-8>
)

target_link_libraries(XenosAI PRIVATE
    xenos_implot
    xenos_imgui
    xenos_sqlite3
    nlohmann_json::nlohmann_json
    ixwebsocket::ixwebsocket
    OpenSSL::SSL
    OpenSSL::Crypto
    d3d11
    dxgi
    dwmapi
    winhttp
    ws2_32
    crypt32
    gdiplus
    ole32
    uuid
    shell32
    user32
    gdi32
    shlwapi
    advapi32
    bcrypt
    userenv
    rpcrt4
)

set_target_properties(XenosAI PROPERTIES
    OUTPUT_NAME "XenosAI"
    WIN32_EXECUTABLE TRUE
    VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
)

# Runtime output next to the executable for single-folder deployment.
add_custom_command(TARGET XenosAI POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E echo "XenosAI built: $<TARGET_FILE:XenosAI>"
)
