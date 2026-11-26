cmake_minimum_required(VERSION 3.20)

project(startup
    VERSION 1.0.0
    DESCRIPTION "Cross-platform boot-time service library for Windows and Linux"
    LANGUAGES CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(STARTUP_BUILD_TESTS "Build the startup library tests" OFF)
option(STARTUP_WERROR "Treat compiler warnings as errors" OFF)

# A shared library by default (a DLL on Windows, a .so on Linux). Configure with
# -DBUILD_SHARED_LIBS=OFF to embed the code into an application instead.
if(NOT DEFINED BUILD_SHARED_LIBS)
    set(BUILD_SHARED_LIBS ON)
endif()

set(STARTUP_SOURCES
    src/service.cpp
    src/commandline.cpp
    src/win_quote.cpp
    src/systemd_unit.cpp
)

if(WIN32)
    list(APPEND STARTUP_SOURCES
        src/backend_windows.cpp
        src/autostart_windows.cpp
        src/runtime_windows.cpp)
else()
    list(APPEND STARTUP_SOURCES
        src/backend_systemd.cpp
        src/autostart_linux.cpp
        src/runtime_posix.cpp
        src/process_posix.cpp)
endif()

add_library(startup ${STARTUP_SOURCES})
add_library(startup::startup ALIAS startup)

target_compile_features(startup PUBLIC cxx_std_23)
set_target_properties(startup PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    POSITION_INDEPENDENT_CODE ON)

target_include_directories(startup
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src")

# The export macros must agree between the library and its consumers. BUILD_SHARED_LIBS
# is a compile-time fact, so the definition is public: a consumer that sees the header
# must know whether it is calling through a DLL import table.
target_compile_definitions(startup
    PRIVATE STARTUP_BUILDING
    PUBLIC $<$<BOOL:${BUILD_SHARED_LIBS}>:STARTUP_SHARED>)

find_package(Threads REQUIRED)
target_link_libraries(startup PRIVATE Threads::Threads)
if(WIN32)
    target_link_libraries(startup PRIVATE advapi32)
else()
    # The Linux backend shells out to systemctl and reads /proc/self/exe; no libsystemd
    # dependency, so the library stays usable on hosts without the systemd dev package.
    target_compile_definitions(startup PRIVATE _GNU_SOURCE)
endif()

if(MSVC)
    target_compile_options(startup PRIVATE /W4 /permissive- /utf-8)
    if(STARTUP_WERROR)
        target_compile_options(startup PRIVATE /WX)
    endif()
else()
    target_compile_options(startup PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    if(STARTUP_WERROR)
        target_compile_options(startup PRIVATE -Werror)
    endif()
endif()

if(STARTUP_BUILD_TESTS)
    # Only the test build exports the internal seams; see include/startup/export.h.
    target_compile_definitions(startup PRIVATE STARTUP_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()

# --- Install / find_package support ------------------------------------------------

install(TARGETS startup
    EXPORT startupTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT startupTargets
    FILE startupTargets.cmake
    NAMESPACE startup::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/startup)

configure_package_config_file(
    cmake/startupConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/startupConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/startup)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/startupConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/startupConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/startupConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/startup)
