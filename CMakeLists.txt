cmake_minimum_required(VERSION 3.21)
project(omadrive LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Gui Network Qml Quick QuickControls2 DBus Test)
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(FUSE3 QUIET IMPORTED_TARGET fuse3)
endif()

# Everything but main.cpp, shared by the app and the tests, so each source
# compiles once and a new file in src/ needs no line here.
file(GLOB omadrive_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(REMOVE_ITEM omadrive_sources ${CMAKE_SOURCE_DIR}/src/main.cpp)
add_library(omadrive_core STATIC ${omadrive_sources})
target_include_directories(omadrive_core PUBLIC src)
target_link_libraries(omadrive_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::Network Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::DBus)
if(FUSE3_FOUND)
  target_link_libraries(omadrive_core PUBLIC PkgConfig::FUSE3)
  target_compile_definitions(omadrive_core PUBLIC OMADRIVE_HAS_FUSE3=1)
endif()
option(OMADRIVE_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
target_compile_options(omadrive_core PUBLIC -Wall -Wextra)
if(OMADRIVE_SANITIZERS)
  target_compile_options(omadrive_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(omadrive_core PUBLIC -fsanitize=address,undefined)
endif()

add_executable(omadrive src/main.cpp src/resources.qrc)
target_link_libraries(omadrive PRIVATE omadrive_core)

# The tests load the real Main.qml, so they carry the resources too.
enable_testing()
add_executable(omadrive_tests tests/omadrive_tests.cpp src/resources.qrc)
target_link_libraries(omadrive_tests PRIVATE omadrive_core Qt6::Test)
add_test(NAME omadrive_tests COMMAND omadrive_tests)
set_tests_properties(omadrive_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# `cmake --install build --prefix ~/.local` puts the app in the launcher
# before it is packaged; a package installs the same files under /usr.
include(GNUInstallDirs)
install(TARGETS omadrive RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES share/omadrive.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES share/omadrive.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/omadrive)
