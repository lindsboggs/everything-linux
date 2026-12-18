# SPDX-License-Identifier: GPL-3.0-or-later
# Self-contained unit tests for the index/search core. They build synthetic
# in-memory indexes: no daemon, no root helper, no drives and no user files.
find_package(Qt6 REQUIRED COMPONENTS Core Network Test Widgets DBus)

add_library(everything_index_core STATIC
        ${PROJECT_SOURCE_DIR}/kerything/IndexController.cpp
        ${PROJECT_SOURCE_DIR}/kerything/IndexController.h
        ${PROJECT_SOURCE_DIR}/kerything/IndexPersistenceManager.cpp
        ${PROJECT_SOURCE_DIR}/kerything/IndexPersistenceManager.h
        ${PROJECT_SOURCE_DIR}/kerything/SearchFilterUtils.cpp
        ${PROJECT_SOURCE_DIR}/kerything/SearchFilterUtils.h
)
target_include_directories(everything_index_core
        PUBLIC
        ${PROJECT_SOURCE_DIR}/kerything
        ${PROJECT_SOURCE_DIR}/shared
        ${RE2_INCLUDE_DIRS}
)
target_compile_definitions(everything_index_core PUBLIC QT_NO_KEYWORDS)
target_compile_options(everything_index_core PRIVATE ${RE2_CFLAGS_OTHER})
target_link_libraries(everything_index_core
        PUBLIC
        TBB::tbb
        Qt6::Core
        ${RE2_LIBRARIES}
)

set(EVERYTHING_TESTS
        tst_filterparsing
        tst_searchengine
        tst_searchfilterutils
        tst_visibility
        tst_integrity
        tst_singleinstance
        tst_tier1_utils
        tst_ntfs_mft
        tst_overflow_backoff
)

# tst_tier1_utils talks D-Bus only on a private session bus with no service
# directories, so nothing is ever activated or reached on the user's desktop bus.
find_program(EVERYTHING_DBUS_RUN_SESSION dbus-run-session)
set(EVERYTHING_TEST_BUS_CONFIG "${CMAKE_CURRENT_BINARY_DIR}/test-session-bus.conf")
file(WRITE "${EVERYTHING_TEST_BUS_CONFIG}" [=[<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:tmpdir=/tmp</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
]=])
foreach(test ${EVERYTHING_TESTS})
    add_executable(${test} ${test}.cpp TestIndexFixture.h)
    target_link_libraries(${test} PRIVATE everything_index_core Qt6::Test)
    if(test STREQUAL "tst_searchengine")
        # The framer is not part of the index-core test library.
        target_sources(${test} PRIVATE
                ${PROJECT_SOURCE_DIR}/shared/SocketFramer.cpp
                ${PROJECT_SOURCE_DIR}/shared/SocketFramer.h)
    elseif(test STREQUAL "tst_singleinstance")
        target_sources(${test} PRIVATE
                ${PROJECT_SOURCE_DIR}/kerything/SingleInstanceServer.cpp
                ${PROJECT_SOURCE_DIR}/kerything/SingleInstanceServer.h)
        target_link_libraries(${test} PRIVATE Qt6::Network)
    elseif(test STREQUAL "tst_tier1_utils")
        target_sources(${test} PRIVATE
                ${PROJECT_SOURCE_DIR}/kerything/DeviceCapabilities.cpp
                ${PROJECT_SOURCE_DIR}/kerything/DeviceCapabilities.h
                ${PROJECT_SOURCE_DIR}/kerything/FileModel.cpp
                ${PROJECT_SOURCE_DIR}/kerything/FileModel.h
                ${PROJECT_SOURCE_DIR}/kerything/FileOperations.cpp
                ${PROJECT_SOURCE_DIR}/kerything/FileOperations.h
                ${PROJECT_SOURCE_DIR}/kerything/GuiUtils.cpp
                ${PROJECT_SOURCE_DIR}/kerything/GuiUtils.h
                ${PROJECT_SOURCE_DIR}/kerything/Preferences.cpp
                ${PROJECT_SOURCE_DIR}/kerything/Preferences.h
                ${PROJECT_SOURCE_DIR}/kerything/SingleInstanceServer.cpp
                ${PROJECT_SOURCE_DIR}/kerything/SingleInstanceServer.h)
        target_link_libraries(${test} PRIVATE Qt6::Widgets Qt6::Network Qt6::DBus PkgConfig::GIO)
    elseif(test STREQUAL "tst_ntfs_mft")
        # The NTFS scanner engine alone; it never opens a device in this test.
        target_sources(${test} PRIVATE
                ${PROJECT_SOURCE_DIR}/kerythingd/scanners/NtfsScannerEngine.cpp
                ${PROJECT_SOURCE_DIR}/kerythingd/scanners/NtfsScannerEngine.h)
        target_include_directories(${test} PRIVATE
                ${PROJECT_SOURCE_DIR}/kerythingd
                ${PROJECT_SOURCE_DIR}/kerythingd/scanners)
    endif()
    if(test STREQUAL "tst_tier1_utils" AND EVERYTHING_DBUS_RUN_SESSION)
        add_test(NAME ${test} COMMAND ${EVERYTHING_DBUS_RUN_SESSION}
                --config-file=${EVERYTHING_TEST_BUS_CONFIG} -- $<TARGET_FILE:${test}>)
        set(test_private_bus "EVERYTHING_TEST_PRIVATE_BUS=1")
    else()
        add_test(NAME ${test} COMMAND ${test})
        set(test_private_bus "EVERYTHING_TEST_PRIVATE_BUS=0")
    endif()
    # Keep every QStandardPaths location inside the build tree, and fail a
    # hung walk instead of waiting forever.
    set(test_home "${CMAKE_CURRENT_BINARY_DIR}/${test}-home")
    set_tests_properties(${test} PROPERTIES
            TIMEOUT 120
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QPA_PLATFORMTHEME=;XDG_STATE_HOME=${test_home}/state;XDG_DATA_HOME=${test_home}/data;XDG_CONFIG_HOME=${test_home}/config;XDG_CACHE_HOME=${test_home}/cache;${test_private_bus};DISPLAY=;WAYLAND_DISPLAY="
    )
endforeach()
