cmake_minimum_required(VERSION 3.22)
project(lerp-archive VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(LERP_FILES_ENGINE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../lerp-files/engine"
    CACHE PATH "Path to the vendored Luciole engine directory")
add_subdirectory("${LERP_FILES_ENGINE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/engine")

find_package(LerpKit 1.0 REQUIRED)
find_package(Qt6 REQUIRED COMPONENTS Core Gui)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBARCHIVE REQUIRED IMPORTED_TARGET libarchive)

lerpkit_add_app(archive
  APP_SOURCE src/ArchiveApp.cpp
  CORE_SOURCES
    core/ArchiveCore.cpp
  INCLUDES
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
  EXTRA_LIBS lerp-files-engine PkgConfig::LIBARCHIVE Qt6::Gui
  DESKTOP_FILES desktop/org.lerp.ArchiveManager.desktop
)

target_sources(lerpkit-archive PRIVATE src/ArchivePreview.cpp)
target_compile_options(lerpkit-archive PRIVATE -Wall -Wextra)
if(TARGET lerp-archive-compiled)
  target_sources(lerp-archive-compiled PRIVATE src/ArchivePreview.cpp)
  target_compile_options(lerp-archive-compiled PRIVATE -Wall -Wextra)
endif()

enable_testing()
add_executable(archive_core_test
  tests/archive_core_test.cpp
  core/ArchiveCore.cpp
)
target_include_directories(archive_core_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/core")
target_compile_options(archive_core_test PRIVATE -Wall -Wextra)
target_link_libraries(archive_core_test PRIVATE lerp-files-engine PkgConfig::LIBARCHIVE)
add_test(NAME archive_core_test COMMAND archive_core_test)
