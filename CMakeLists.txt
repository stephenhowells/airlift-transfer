cmake_minimum_required(VERSION 3.21)
# The one place the version lives: the app reports it and the PKGBUILD reads it.
project(airlift VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Gui Network Qml Quick QuickControls2 Concurrent DBus Test)
find_package(PkgConfig REQUIRED)
# SFTP, and the desktop's keyring (the Secret Service).
pkg_check_modules(LIBSSH REQUIRED IMPORTED_TARGET libssh>=0.11)
pkg_check_modules(LIBSECRET REQUIRED IMPORTED_TARGET libsecret-1)
# The transfer journal.
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
# S3, R2 and FTP; libcrypto reads an FTPS certificate to pin its key.
pkg_check_modules(LIBCURL REQUIRED IMPORTED_TARGET libcurl>=7.80)
pkg_check_modules(LIBCRYPTO REQUIRED IMPORTED_TARGET libcrypto)

# Everything but main.cpp, shared by the app and the tests, so each source
# compiles once and a new file in src/ needs no line here.
file(GLOB airlift_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(REMOVE_ITEM airlift_sources ${CMAKE_SOURCE_DIR}/src/main.cpp)
add_library(airlift_core STATIC ${airlift_sources})
target_include_directories(airlift_core PUBLIC src)
target_link_libraries(airlift_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::Network Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::Concurrent Qt6::DBus
  PkgConfig::LIBSSH PkgConfig::LIBSECRET PkgConfig::SQLITE3 PkgConfig::LIBCURL PkgConfig::LIBCRYPTO)
target_compile_options(airlift_core PUBLIC -Wall -Wextra)

add_executable(airlift-transfer src/main.cpp src/resources.qrc)
target_link_libraries(airlift-transfer PRIVATE airlift_core)
target_compile_definitions(airlift-transfer PRIVATE AIRLIFT_VERSION="${PROJECT_VERSION}")

# The tests load the real Main.qml, so they carry the resources too.
enable_testing()
add_executable(airlift_tests tests/airlift_tests.cpp tests/fakefilesystem.h tests/fakeftp.h src/resources.qrc)
target_link_libraries(airlift_tests PRIVATE airlift_core Qt6::Test)
add_test(NAME airlift_tests COMMAND airlift_tests)
set_tests_properties(airlift_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# Against a real sshd on a loopback port, and an in-process libssh server
# for the sign-in methods an unprivileged sshd can't check (passwords, codes).
add_executable(airlift_sftp_tests tests/sftp_tests.cpp tests/sshd.h tests/fakesshserver.h src/resources.qrc)
target_link_libraries(airlift_sftp_tests PRIVATE airlift_core Qt6::Test)
add_test(NAME airlift_sftp_tests COMMAND airlift_sftp_tests)
set_tests_properties(airlift_sftp_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# Against tests/fakes3.py, a fake S3 that checks every signature itself.
add_executable(airlift_s3_tests tests/s3_tests.cpp src/resources.qrc)
target_link_libraries(airlift_s3_tests PRIVATE airlift_core Qt6::Test)
add_test(NAME airlift_s3_tests COMMAND airlift_s3_tests)
set_tests_properties(airlift_s3_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# The listing parser against real captures in tests/listings, and the FTP
# file system against tests/fakeftp.py, a scripted FTP and FTPS server.
add_executable(airlift_ftp_tests tests/ftp_tests.cpp tests/fakeftp.h src/resources.qrc)
target_link_libraries(airlift_ftp_tests PRIVATE airlift_core Qt6::Test)
add_test(NAME airlift_ftp_tests COMMAND airlift_ftp_tests)
set_tests_properties(airlift_ftp_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# Against real servers and buckets (see the file's header). Built, but not
# run by ctest: CI has nothing to point it at.
add_executable(airlift_live_tests tests/live_tests.cpp)
target_link_libraries(airlift_live_tests PRIVATE airlift_core Qt6::Test)

# `cmake --install build --prefix ~/.local` puts the app in the launcher
# before it is packaged; a package installs the same files under /usr.
include(GNUInstallDirs)
install(TARGETS airlift-transfer RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES share/airlift-transfer.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES share/airlift-transfer.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES share/airlift-transfer.1 DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/airlift-transfer)
# The font is compiled into the binary; its licence goes with it.
install(FILES src/fonts/InstrumentSans-OFL.txt DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/airlift-transfer)
