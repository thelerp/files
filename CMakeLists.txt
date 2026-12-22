cmake_minimum_required(VERSION 3.22)
project(lerp-files VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)
find_package(LerpKit 1.0 REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0)

add_subdirectory(engine)

add_library(lerp-files-core STATIC
  core/FileTypes.cpp
  core/GioHelpers.cpp
  src/FileEngine.cpp
  src/FileManagerDbus.cpp
  src/VolumeHelpers.cpp
)
target_compile_features(lerp-files-core PUBLIC cxx_std_23)
set_target_properties(lerp-files-core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(lerp-files-core PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/core"
)
target_link_libraries(lerp-files-core PUBLIC Qt6::Core PkgConfig::GIO lerp-files-engine)
target_compile_options(lerp-files-core PRIVATE -O2 -Wall -Wextra)

lerpkit_add_app(files
  APP_SOURCE src/FilesApp.cpp
  CORE_SOURCES
    src/FileEngine.hpp
    src/FileManagerDbus.hpp
    src/FilesApp.hpp
    src/FilesArchiveBrowser.hpp
    src/FilesArchiveBrowser.cpp
    src/FilesPermissionsSheet.hpp
    src/FilesPermissionsSheet.cpp
    src/FilesDiskUsageSheet.hpp
    src/FilesDiskUsageSheet.cpp
    src/FilesSidebar.cpp
    src/FilesViews.cpp
    src/FilesBrowse.cpp
    src/FilesOperations.cpp
    src/FilesDialogs.cpp
    src/FilesMenus.cpp
    src/FilesPreview.cpp
  INCLUDES
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
  EXTRA_LIBS
    Lerp::Kit
    lerp-files-core
  DESKTOP_FILES desktop/org.lerp.Files.desktop
)
target_compile_options(lerp-core-files PRIVATE -Wall -Wextra)

configure_file(
  desktop/org.freedesktop.FileManager1.service.in
  "${CMAKE_CURRENT_BINARY_DIR}/org.freedesktop.FileManager1.service"
  @ONLY
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/org.freedesktop.FileManager1.service"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/dbus-1/services"
)

lerpkit_add_app(chooser
  APP_SOURCE src/FileChooserApp.cpp
  CORE_SOURCES
    src/FileChooserApp.hpp
    src/FileChooserViews.cpp
  INCLUDES
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
  EXTRA_LIBS
    Lerp::Kit
    lerp-files-core
  DESKTOP_FILES desktop/org.lerp.FileChooser.desktop
)
target_compile_options(lerp-core-chooser PRIVATE -Wall -Wextra)

option(LERP_FILES_BUILD_TESTS "Build Lerp Files safety & engine tests" ON)
if(LERP_FILES_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
