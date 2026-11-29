# widescreen-aja: the helper of Widescreen for AJA cards (see widescreen-aja.cpp). It is built against libajantv2,
# AJA's open-source NTV2 SDK (MIT licence), which is fetched at the tag below while the build is configured; only the
# library itself is built (no demos, tools, tests, Qt, driver or plug-in loading).
#
#   cmake -S aja -B build -DCMAKE_BUILD_TYPE=Release        (Windows: -A x64; macOS: -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64")
#   cmake --build build --config Release
cmake_minimum_required(VERSION 3.15)
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)      # (CMAKE_MSVC_RUNTIME_LIBRARY)
endif()
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

set(LIBAJANTV2_TAG "ntv2_18_0_0" CACHE STRING "The libajantv2 release tag to build against")
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Oldest macOS it runs on")
endif()

project(widescreen_aja C CXX)

# Windows: the C runtime inside the program (/MT), so no Visual C++ redistributable is needed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(AJA_MSVC_RUNTIME_LIBRARY "${CMAKE_MSVC_RUNTIME_LIBRARY}")

set(AJANTV2_BUILD_OPENSOURCE ON CACHE BOOL "" FORCE)
set(AJANTV2_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(AJANTV2_DISABLE_DEMOS ON CACHE BOOL "" FORCE)
set(AJANTV2_DISABLE_DRIVER ON CACHE BOOL "" FORCE)
set(AJANTV2_DISABLE_TESTS ON CACHE BOOL "" FORCE)
set(AJANTV2_DISABLE_TOOLS ON CACHE BOOL "" FORCE)
set(AJANTV2_DISABLE_PLUGIN_LOAD ON CACHE BOOL "" FORCE)
set(AJANTV2_DISABLE_RDMA ON CACHE BOOL "" FORCE)
set(AJA_DISABLE_QT ON CACHE BOOL "" FORCE)
set(AJA_DISABLE_AMD ON CACHE BOOL "" FORCE)
set(AJA_DISABLE_NVIDIA ON CACHE BOOL "" FORCE)
set(AJA_INSTALL_HEADERS OFF CACHE BOOL "" FORCE)
set(AJA_INSTALL_CMAKE OFF CACHE BOOL "" FORCE)
set(AJA_INSTALL_MISC OFF CACHE BOOL "" FORCE)
set(AJA_INSTALL_SOURCES OFF CACHE BOOL "" FORCE)
set(AJA_INSTALL_LIBS OFF CACHE BOOL "" FORCE)

include(FetchContent)
FetchContent_Declare(libajantv2
    GIT_REPOSITORY https://github.com/aja-video/libajantv2.git
    GIT_TAG        ${LIBAJANTV2_TAG}
    GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(libajantv2)

add_executable(widescreen-aja widescreen-aja.cpp)
set_target_properties(widescreen-aja PROPERTIES CXX_STANDARD 11 CXX_STANDARD_REQUIRED ON)
target_link_libraries(widescreen-aja PRIVATE ajantv2)
if(APPLE)
    target_link_libraries(widescreen-aja PRIVATE "-framework CoreFoundation" "-framework IOKit" "-framework Foundation")
elseif(UNIX)
    find_package(Threads REQUIRED)
    target_link_libraries(widescreen-aja PRIVATE Threads::Threads)
endif()

# The licence of libajantv2, next to the program.
add_custom_command(TARGET widescreen-aja POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy "${libajantv2_SOURCE_DIR}/LICENSE" "$<TARGET_FILE_DIR:widescreen-aja>/libajantv2-LICENSE.txt")
