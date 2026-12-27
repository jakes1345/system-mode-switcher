cmake_minimum_required(VERSION 3.22)
project(obsidian-citadel VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(CITADEL_BUILD_GUI "Build the Qt Widgets dashboard" ON)
option(CITADEL_BUILD_TESTS "Build the test suite" ON)

find_package(Qt6 6.2 REQUIRED COMPONENTS Core DBus Network)
if(CITADEL_BUILD_GUI)
    find_package(Qt6 6.2 REQUIRED COMPONENTS Gui Widgets)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)
add_compile_definitions(
    QT_NO_CAST_FROM_ASCII
    QT_NO_URL_CAST_FROM_STRING
    CITADEL_VERSION="${PROJECT_VERSION}"
)

# ── Shared core: config, probes, apply script, protocol, telemetry ──────────
add_library(citadel_core STATIC
    src/core/toml.cpp
    src/core/config.cpp
    src/core/shell.cpp
    src/core/probes.cpp
    src/core/applyscript.cpp
    src/core/protocol.cpp
    src/core/hubclient.cpp
    src/core/telemetry.cpp
    src/core/logger.cpp
    src/core/livestate.cpp
    src/core/modestatus.cpp
)
target_include_directories(citadel_core PUBLIC src)
target_link_libraries(citadel_core PUBLIC Qt6::Core Qt6::DBus Qt6::Network)

# ── Root daemon ─────────────────────────────────────────────────────────────
add_executable(citadel-hub
    src/hub/main.cpp
    src/hub/policy.cpp
    src/hub/reconciler.cpp
    src/hub/server.cpp
)
target_link_libraries(citadel-hub PRIVATE citadel_core)

# ── CLI ─────────────────────────────────────────────────────────────────────
add_executable(obsidian-citadel-cli src/cli/main.cpp)
target_link_libraries(obsidian-citadel-cli PRIVATE citadel_core)

# ── Dashboard + tray ────────────────────────────────────────────────────────
if(CITADEL_BUILD_GUI)
    add_executable(obsidian-citadel
        src/gui/main.cpp
        src/gui/mainwindow.cpp
        src/gui/servicepanel.cpp
        src/gui/tuningpanel.cpp
        src/gui/profilesidebar.cpp
        src/gui/widgets.cpp
        src/gui/tray.cpp
        src/gui/notify.cpp
        src/gui/resources.qrc
    )
    target_link_libraries(obsidian-citadel PRIVATE citadel_core Qt6::Gui Qt6::Widgets)
endif()

# ── Tests ───────────────────────────────────────────────────────────────────
if(CITADEL_BUILD_TESTS)
    enable_testing()
    find_package(Qt6 6.2 REQUIRED COMPONENTS Test)
    add_executable(test_core tests/test_core.cpp)
    target_link_libraries(test_core PRIVATE citadel_core Qt6::Test)
    target_compile_definitions(test_core PRIVATE CITADEL_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    add_test(NAME test_core COMMAND test_core)

    add_executable(test_hub tests/test_hub.cpp src/hub/policy.cpp src/hub/reconciler.cpp src/hub/server.cpp)
    target_link_libraries(test_hub PRIVATE citadel_core Qt6::Test)
    target_include_directories(test_hub PRIVATE src/hub)
    target_compile_definitions(test_hub PRIVATE CITADEL_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        CITADEL_CLI="$<TARGET_FILE:obsidian-citadel-cli>")
    add_dependencies(test_hub obsidian-citadel-cli)
    add_test(NAME test_hub COMMAND test_hub)
endif()

# ── Install (root-owned tree under /opt/obsidian-citadel by default) ───────
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX /opt/obsidian-citadel CACHE PATH "Install prefix" FORCE)
endif()
install(TARGETS citadel-hub obsidian-citadel-cli RUNTIME DESTINATION bin)
install(PROGRAMS internal/deploy/setup_tor.sh DESTINATION bin RENAME citadel-tor-setup)
if(CITADEL_BUILD_GUI)
    install(TARGETS obsidian-citadel RUNTIME DESTINATION bin)
endif()
