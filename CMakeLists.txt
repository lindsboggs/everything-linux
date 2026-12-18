# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

cmake_minimum_required(VERSION 4.2)
project(kerything)

include(GNUInstallDirs)
include(CheckIPOSupported)

check_ipo_supported(RESULT KERYTHING_IPO_SUPPORTED OUTPUT KERYTHING_IPO_ERROR)

if(KERYTHING_IPO_SUPPORTED)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
else()
    message(STATUS "IPO/LTO not supported: ${KERYTHING_IPO_ERROR}")
endif()

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Qt and KDE require these for code generation (MOC, UI, Resources)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

# Find TBB for parallel algorithms
find_package(TBB REQUIRED)

# Find Qt6 components
find_package(Qt6 REQUIRED COMPONENTS
        Widgets
        Core
        Network
        Concurrent
        DBus
)

option(KERYTHING_WITH_KF6 "Use KDE Frameworks 6, including KDE KIO for opening files" ON)
option(KERYTHING_ENABLE_LOGGING "Enable verbose runtime logging" OFF)
option(KERYTHING_ENABLE_MEMORY_STATS "Enable the GUI memory statistics dialog" OFF)
# Shown by `everything --version` and Help > About ("<this> (based on Kerything 2.9.0)").
# PKGBUILD passes its own pkgver-pkgrel.
set(EVERYTHING_PACKAGE_VERSION "0.5.0-8" CACHE STRING "Everything for Linux package version (pkgver-pkgrel)")

if(KERYTHING_WITH_KF6)
    # Find KDE Frameworks components
    find_package(ECM REQUIRED NO_MODULE)
    set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH})

    find_package(KF6 REQUIRED COMPONENTS
            CoreAddons
            I18n
            KIO
            XmlGui
    )
endif()

# Find PkgConfig
find_package(PkgConfig REQUIRED)

# Check for both ext2fs and com_err
pkg_check_modules(EXT2FS REQUIRED ext2fs com_err)

# libblkid (util-linux) for device inventory in the daemon
pkg_check_modules(BLKID REQUIRED blkid)

# libudev for monitoring device changes (USB plugged in,
# partitions appearing/disappearing, filesystem label changes, etc.
pkg_check_modules(UDEV REQUIRED libudev)

# libmount (util-linux) for monitoring mount table changes
pkg_check_modules(MOUNT REQUIRED mount)


# gio-unix-2.0 provides GDesktopAppInfo for Open With.
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0)

# RE2 for fast, predictable user-supplied regular expressions in the GUI search path
pkg_check_modules(RE2 REQUIRED re2)

add_executable(kerything
        kerything/SystemTheme.cpp
        kerything/SystemTheme.h
        kerything/main.cpp
        kerything/AppController.cpp
        kerything/AppController.h
        kerything/BlockDeviceDisplayUtils.cpp
        kerything/BlockDeviceDisplayUtils.h
        kerything/DaemonClient.cpp
        kerything/DaemonClient.h
        kerything/DeviceCapabilities.cpp
        kerything/DeviceCapabilities.h
        kerything/DevicePickerDialog.cpp
        kerything/DevicePickerDialog.h
        kerything/DevicePreferenceChange.h
        kerything/FileModel.cpp
        kerything/FileModel.h
        kerything/GuiUtils.cpp
        kerything/GuiUtils.h
        kerything/HoverRowHighlight.cpp
        kerything/HoverRowHighlight.h
        kerything/IndexController.cpp
        kerything/IndexController.h
        kerything/IndexPersistenceManager.cpp
        kerything/IndexPersistenceManager.h
        kerything/MainWindow.cpp
        kerything/MainWindow.h
        kerything/OrganizeBookmarksDialog.cpp
        kerything/OrganizeBookmarksDialog.h
        kerything/OverflowRescanBackoff.h
        kerything/Preferences.cpp
        kerything/Preferences.h
        kerything/PreferencesDialog.cpp
        kerything/PreferencesDialog.h
        kerything/PreferencesDialogPage.h
        kerything/PreviewMetadata.h
        kerything/ResultsGrid.cpp
        kerything/ResultsGrid.h
        kerything/ThumbnailCache.cpp
        kerything/ThumbnailCache.h
        kerything/FileOperations.cpp
        kerything/FileOperations.h
        kerything/SearchResultColumns.h
        kerything/SearchFilterUtils.cpp
        kerything/SearchFilterUtils.h
        kerything/SaveSearchFilterDialog.cpp
        kerything/SaveSearchFilterDialog.h
        kerything/SearchResultTableView.cpp
        kerything/SearchResultTableView.h
        kerything/SingleInstanceServer.cpp
        kerything/SingleInstanceServer.h
        shared/BlockDevice.h
        shared/FileRecord.h
        shared/LiveUpdateEvent.h
        shared/Protocol.h
        shared/SocketFramer.cpp
        shared/SocketFramer.h
        shared/Version.h
)

add_executable(kerythingd
        kerythingd/main.cpp
        kerythingd/BlockDeviceHelper.cpp
        kerythingd/BlockDeviceHelper.h
        kerythingd/ClientConnection.cpp
        kerythingd/ClientConnection.h
        kerythingd/DeviceChangeMonitor.cpp
        kerythingd/DeviceChangeMonitor.h
        kerythingd/FanotifyHandleResolver.cpp
        kerythingd/FanotifyHandleResolver.h
        kerythingd/FanotifyWatcher.cpp
        kerythingd/FanotifyWatcher.h
        kerythingd/LiveUpdateManager.cpp
        kerythingd/LiveUpdateManager.h
        kerythingd/ScanJob.h
        kerythingd/ScannerHelper.cpp
        kerythingd/ScannerHelper.h
        kerythingd/ScannerWorker.cpp
        kerythingd/ScannerWorker.h
        kerythingd/Server.cpp
        kerythingd/Server.h
        kerythingd/ThrottledProgressReporter.h
        kerythingd/scanners/BtrfsScannerEngine.cpp
        kerythingd/scanners/BtrfsScannerEngine.h
        kerythingd/scanners/Ext4ScannerEngine.cpp
        kerythingd/scanners/Ext4ScannerEngine.h
        kerythingd/scanners/GenericMountedScannerEngine.cpp
        kerythingd/scanners/GenericMountedScannerEngine.h
        kerythingd/scanners/NtfsScannerEngine.cpp
        kerythingd/scanners/NtfsScannerEngine.h
        shared/BlockDevice.h
        shared/FileRecord.h
        shared/LiveUpdateEvent.h
        shared/Protocol.h
        shared/SocketFramer.cpp
        shared/SocketFramer.h
)

if(KERYTHING_WITH_KF6)
    target_compile_definitions(kerything PRIVATE KERYTHING_WITH_KF6)
endif()

if(KERYTHING_ENABLE_LOGGING)
    target_compile_definitions(kerything PRIVATE KERYTHING_ENABLE_LOGGING)
    target_compile_definitions(kerythingd PRIVATE KERYTHING_ENABLE_LOGGING)
endif()

if(KERYTHING_ENABLE_MEMORY_STATS)
    target_compile_definitions(kerything PRIVATE KERYTHING_ENABLE_MEMORY_STATS)
endif()

target_compile_definitions(kerything PRIVATE QT_NO_KEYWORDS
        EVERYTHING_PACKAGE_VERSION="${EVERYTHING_PACKAGE_VERSION}")

target_compile_definitions(kerythingd PRIVATE QT_NO_KEYWORDS)

target_compile_options(kerything
        PRIVATE
        $<$<CONFIG:Release>:-O2>
        ${RE2_CFLAGS_OTHER}
)

target_compile_options(kerythingd
        PRIVATE
        $<$<CONFIG:Release>:-O2>
)

# The daemon runs as root and parses raw on-disk metadata, so it gets the
# distro hardening set itself instead of relying on makepkg buildflags (the
# PKGBUILD keeps !buildflags for the GUI). _FORTIFY_SOURCE only works with
# optimization, so it is limited to optimized configurations; -U first avoids
# a redefinition clash with any value already present in CXXFLAGS.
set(KERYTHINGD_OPTIMIZED_CONFIG "$<CONFIG:Release,RelWithDebInfo,MinSizeRel>")
target_compile_options(kerythingd
        PRIVATE
        -fstack-protector-strong
        -fstack-clash-protection
        $<${KERYTHINGD_OPTIMIZED_CONFIG}:-U_FORTIFY_SOURCE>
        $<${KERYTHINGD_OPTIMIZED_CONFIG}:-D_FORTIFY_SOURCE=3>
)
target_compile_definitions(kerythingd PRIVATE _GLIBCXX_ASSERTIONS)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|i[3-6]86)$")
    target_compile_options(kerythingd PRIVATE -fcf-protection)
endif()
target_link_options(kerythingd PRIVATE "LINKER:-z,relro" "LINKER:-z,now")

target_link_libraries(kerything
        PRIVATE
        TBB::tbb # Parallelism
        Qt6::Widgets
        Qt6::Network
        Qt6::Concurrent
        Qt6::DBus # org.freedesktop.FileManager1 (Show in File Manager)
        ${RE2_LIBRARIES}
)

if(KERYTHING_WITH_KF6)
    target_link_libraries(kerything
            PRIVATE
            KF6::CoreAddons
            KF6::KIOGui
            KF6::KIOWidgets
            KF6::Service
            KF6::XmlGui
    )
endif()

target_link_libraries(kerythingd
        PRIVATE
        Qt6::Core
        Qt6::Network
        ${BLKID_LIBRARIES}
        ${EXT2FS_LIBRARIES} # Lib for parsing EXT4 inodes
        ${UDEV_LIBRARIES}
        ${MOUNT_LIBRARIES}
)

target_include_directories(kerything
        PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/shared"
        ${RE2_INCLUDE_DIRS}
)

target_include_directories(kerythingd
        PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/shared"
        ${EXT2FS_INCLUDE_DIRS}
        ${UDEV_INCLUDE_DIRS}
        ${MOUNT_INCLUDE_DIRS}
)

target_compile_options(kerythingd
        PRIVATE
        ${EXT2FS_CFLAGS_OTHER}
        ${BLKID_CFLAGS_OTHER}
        ${UDEV_CFLAGS_OTHER}
        ${MOUNT_CFLAGS_OTHER}
)

target_link_options(kerythingd
        PRIVATE
        ${EXT2FS_LDFLAGS_OTHER}
        ${BLKID_LDFLAGS_OTHER}
        ${UDEV_LDFLAGS_OTHER}
        ${MOUNT_LDFLAGS_OTHER}
)

# Installed app: no service, socket unit, sysusers, or boot activation.
set_target_properties(kerything PROPERTIES OUTPUT_NAME everything)
set_target_properties(kerythingd PROPERTIES OUTPUT_NAME everything-daemon)
install(TARGETS kerything RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS kerythingd RUNTIME DESTINATION ${CMAKE_INSTALL_LIBDIR}/everything)
install(DIRECTORY DESTINATION ${CMAKE_INSTALL_LIBDIR}/everything/runtime)
install(FILES packaging/io.github.lindsboggs.everything-linux.policy
        DESTINATION ${CMAKE_INSTALL_DATADIR}/polkit-1/actions)
install(FILES packaging/50-everything.rules
        DESTINATION ${CMAKE_INSTALL_DATADIR}/polkit-1/rules.d)
install(FILES packaging/everything.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
foreach(size 16 32 48 256)
    install(FILES kerything/icons/${size}-apps-kerything.png
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/${size}x${size}/apps
        RENAME everything.png)
endforeach()
install(FILES LICENSE LICENSES/Flea-MIT.txt
        DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/everything-linux)

# Add an uninstall target
if(NOT TARGET uninstall)
    configure_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake_uninstall.cmake.in"
            "${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake"
            IMMEDIATE @ONLY)

    add_custom_target(uninstall
            COMMAND ${CMAKE_COMMAND} -P "${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake")
endif()

target_link_libraries(kerything PRIVATE PkgConfig::GIO)

# Unit tests (CTest + QtTest). Disable with -DBUILD_TESTING=OFF.
option(BUILD_TESTING "Build the unit tests" ON)
if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()
