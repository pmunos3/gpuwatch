cmake_minimum_required(VERSION 3.21)
project(gpuwatch LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Gui Network Qml Quick QuickControls2 DBus Sql Test)

# Everything but main.cpp, shared by the app and the tests, so each source
# compiles once and a new file in src/ needs no line here.
file(GLOB gpuwatch_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(REMOVE_ITEM gpuwatch_sources ${CMAKE_SOURCE_DIR}/src/main.cpp)
add_library(gpuwatch_core STATIC ${gpuwatch_sources})
target_include_directories(gpuwatch_core PUBLIC src)
target_link_libraries(gpuwatch_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::Network Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::DBus Qt6::Sql)
if(MSVC)
  # MSVC rejects -Wextra; /W4 is the nearest equivalent and the Qt build
  # on MSVC already carries equivalent warnings. /permissive- turns on
  # standards-conforming lookup, which Qt 6 assumes.
  target_compile_options(gpuwatch_core PUBLIC /W4 /permissive-)
else()
  target_compile_options(gpuwatch_core PUBLIC -Wall -Wextra)
endif()

add_executable(gpuwatch src/main.cpp src/resources.qrc)
target_link_libraries(gpuwatch PRIVATE gpuwatch_core)

# The tests load the real Main.qml, so they carry the resources too.
# gpuwatch_tests uses GCC statement-expression syntax (`({...})`) in the
# QTRY_VERIFY_WITH_TIMEOUT macros, which MSVC doesn't accept. Rather than
# rewrite every occurrence, build the test target only when the compiler
# is GCC or Clang — the CI's Linux job already runs it on every push, so
# coverage isn't lost by skipping it on Windows for now.
enable_testing()
if(NOT MSVC)
  add_executable(gpuwatch_tests tests/gpuwatch_tests.cpp src/resources.qrc)
  target_link_libraries(gpuwatch_tests PRIVATE gpuwatch_core Qt6::Test)
  add_test(NAME gpuwatch_tests COMMAND gpuwatch_tests)
  set_tests_properties(gpuwatch_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)
endif()

# `cmake --install build --prefix ~/.local` puts the app in the launcher
# before it is packaged; a package installs the same files under /usr.
# On Windows the layout is a flat tray-portable bundle: windeployqt fills
# in the Qt runtime next to gpuwatch.exe and the release workflow zips
# the whole directory, so only the binary itself goes through install().
include(GNUInstallDirs)
install(TARGETS gpuwatch RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/gpuwatch)

if(UNIX AND NOT APPLE)
  install(FILES share/gpuwatch.desktop
    DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
  install(FILES share/gpuwatch.svg
    DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)

  # Tray-only daemon artifacts. The systemd user unit is the preferred way
  # to start gpuwatch --quiet with the desktop session; the XDG autostart
  # .desktop is a fallback for sessions that don't run `systemctl --user`.
  # Both call `gpuwatch --quiet` (tray + alerts, no window); enable
  # whichever one the user's desktop honors. These have no analogue on
  # Windows — the Windows build relies on QSystemTrayIcon alone for v0.21
  # (startup-on-login is a v0.22 item).
  install(FILES share/gpuwatch.service
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/systemd/user)
  install(FILES share/gpuwatch-autostart.desktop
    DESTINATION ${CMAKE_INSTALL_DATADIR}/gpuwatch)
  # AMD sysfs emitter: ship alongside the binary so a packaged install has
  # the script on disk too (the resource-embedded copy is the canonical one
  # at runtime; this is handy for debugging and manual invocation). The
  # Linux-only amdgpu kernel surface has no Windows counterpart.
  install(PROGRAMS share/gpuwatch-amdgpu-sysfs.sh
    DESTINATION ${CMAKE_INSTALL_DATADIR}/gpuwatch)
endif()
