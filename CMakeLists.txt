cmake_minimum_required(VERSION 3.21)
# The one place the version lives: the app reports it and the PKGBUILD reads it.
project(portage VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Gui Network Qml Quick QuickControls2 Concurrent Test)

# Everything but main.cpp, shared by the app and the tests, so each source
# compiles once and a new file in src/ needs no line here.
file(GLOB portage_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(REMOVE_ITEM portage_sources ${CMAKE_SOURCE_DIR}/src/main.cpp)
add_library(portage_core STATIC ${portage_sources})
target_include_directories(portage_core PUBLIC src)
target_link_libraries(portage_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::Network Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::Concurrent)
target_compile_options(portage_core PUBLIC -Wall -Wextra)

add_executable(portage-transfer src/main.cpp src/resources.qrc)
target_link_libraries(portage-transfer PRIVATE portage_core)
target_compile_definitions(portage-transfer PRIVATE PORTAGE_VERSION="${PROJECT_VERSION}")

# The tests load the real Main.qml, so they carry the resources too.
enable_testing()
add_executable(portage_tests tests/portage_tests.cpp tests/fakefilesystem.h src/resources.qrc)
target_link_libraries(portage_tests PRIVATE portage_core Qt6::Test)
add_test(NAME portage_tests COMMAND portage_tests)
set_tests_properties(portage_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# `cmake --install build --prefix ~/.local` puts the app in the launcher
# before it is packaged; a package installs the same files under /usr.
include(GNUInstallDirs)
install(TARGETS portage-transfer RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES share/portage-transfer.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES share/portage-transfer.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/portage-transfer)
# The font is compiled into the binary; its licence goes with it.
install(FILES src/fonts/InstrumentSans-OFL.txt DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/portage-transfer)
