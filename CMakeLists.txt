cmake_minimum_required(VERSION 3.18...4.2)
project(pingz VERSION 0.1.0 LANGUAGES C)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
add_compile_definitions(_FILE_OFFSET_BITS=64)

option(PINGZ_TESTS "Build the tests" ON)
set(ZLIBNG_DIR "" CACHE PATH "zlib-ng source tree; empty uses an installed package or downloads the pinned tag")

# Normal variables, so that they apply to zlib-ng without entering the cache
set(BUILD_TESTING OFF)
set(BUILD_SHARED_LIBS OFF)
set(ZLIB_COMPAT OFF)
if(ZLIBNG_DIR)
    add_subdirectory(${ZLIBNG_DIR} zlib-ng EXCLUDE_FROM_ALL)
else()
    find_package(zlib-ng 2.4 CONFIG QUIET)
    if(NOT zlib-ng_FOUND)
        include(FetchContent)
        FetchContent_Declare(zlib-ng
            GIT_REPOSITORY https://github.com/zlib-ng/zlib-ng.git
            GIT_TAG 34be9f8f209e524af03f738234848ec054074bad) # 2.4.0-rc2
        FetchContent_MakeAvailable(zlib-ng)
    endif()
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

add_executable(pingz pingz.c pz_deflate.c pz_file.c pz_format.c pz_inflate.c pz_ring.c)
target_compile_definitions(pingz PRIVATE PINGZ_VERSION="${PROJECT_VERSION}")
target_link_libraries(pingz PRIVATE zlib-ng::zlib Threads::Threads)
if(MSVC)
    target_compile_options(pingz PRIVATE /W4)
else()
    target_compile_options(pingz PRIVATE -Wall -Wextra)
endif()

include(GNUInstallDirs)
install(TARGETS pingz DESTINATION ${CMAKE_INSTALL_BINDIR})

if(PINGZ_TESTS)
    enable_testing()
    add_executable(test_nifti test/nifti.c pz_format.c)
    target_include_directories(test_nifti PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(test_nifti PRIVATE zlib-ng::zlib)
    add_test(NAME nifti COMMAND test_nifti)
    foreach(name roundtrip options)
        add_test(NAME ${name} COMMAND ${CMAKE_COMMAND} -DPINGZ=$<TARGET_FILE:pingz>
            -DWORK=${CMAKE_CURRENT_BINARY_DIR}/${name} -P ${CMAKE_CURRENT_SOURCE_DIR}/test/${name}.cmake)
    endforeach()
endif()
