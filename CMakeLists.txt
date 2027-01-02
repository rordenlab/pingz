cmake_minimum_required(VERSION 3.18...4.2)
# The last part is the release date. Set it by hand, so that the same source always has the same version.
project(pingz VERSION 1.0.20270101 LANGUAGES C)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
add_compile_definitions(_FILE_OFFSET_BITS=64)

option(PINGZ_TESTS "Build the tests" ON)
set(PINGZ_LIBRARY "" CACHE STRING "STATIC or SHARED also builds a library, see pingz.h")
set(ZLIBNG_DIR "" CACHE PATH "zlib-ng source tree; empty uses an installed package or downloads the pinned tag")

# A Linux shared libpingz needs a private, position-independent zlib-ng archive.
set(isolate_zlibng OFF)
if(PINGZ_LIBRARY STREQUAL "SHARED" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(isolate_zlibng ON)
endif()

# Normal variables, so that they apply to zlib-ng without entering the cache
set(BUILD_TESTING OFF)
if(PINGZ_LIBRARY STREQUAL "SHARED")
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()
set(BUILD_SHARED_LIBS OFF)
set(ZLIB_COMPAT OFF)
set(SKIP_INSTALL_ALL ON)
set(zlibng_git GIT_REPOSITORY https://github.com/zlib-ng/zlib-ng.git
    GIT_TAG 34be9f8f209e524af03f738234848ec054074bad) # 2.4.0-rc2
set(zlibng_target zlib-ng::zlib)
if(isolate_zlibng AND TARGET zlib-ng::zlib)
    # A parent project already owns the zlib-ng targets. Build our archive in
    # a separate CMake project so both copies can keep their own configuration.
    include(ExternalProject)
    set(zlibng_source ${zlibng_git})
    if(ZLIBNG_DIR)
        get_filename_component(zlibng_source_dir "${ZLIBNG_DIR}" ABSOLUTE)
        set(zlibng_source SOURCE_DIR "${zlibng_source_dir}")
    endif()
    set(zlibng_build_dir "${CMAKE_CURRENT_BINARY_DIR}/private-zlib-ng")
    set(zlibng_archive "${zlibng_build_dir}/${CMAKE_CFG_INTDIR}/libz-ng.a")
    set(zlibng_cmake_args)
    if(CMAKE_CROSSCOMPILING)
        list(APPEND zlibng_cmake_args "-DCMAKE_SYSTEM_NAME=${CMAKE_SYSTEM_NAME}"
            "-DCMAKE_SYSTEM_PROCESSOR=${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    foreach(var CMAKE_BUILD_TYPE CMAKE_C_COMPILER CMAKE_C_COMPILER_ARG1 CMAKE_C_COMPILER_TARGET
        CMAKE_C_FLAGS CMAKE_SYSROOT CMAKE_TOOLCHAIN_FILE)
        if(DEFINED ${var})
            list(APPEND zlibng_cmake_args "-D${var}:STRING=${${var}}")
        endif()
    endforeach()
    ExternalProject_Add(pingz_zlibng_project ${zlibng_source}
        BINARY_DIR "${zlibng_build_dir}"
        CMAKE_ARGS ${zlibng_cmake_args} -DCMAKE_POSITION_INDEPENDENT_CODE=ON
            -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF -DZLIB_COMPAT=OFF
        BUILD_ALWAYS ON BUILD_BYPRODUCTS "${zlibng_archive}"
        INSTALL_COMMAND "")
    file(MAKE_DIRECTORY "${zlibng_build_dir}")
    add_library(pingz_zlibng STATIC IMPORTED)
    set_target_properties(pingz_zlibng PROPERTIES IMPORTED_LOCATION "${zlibng_archive}"
        INTERFACE_INCLUDE_DIRECTORIES "${zlibng_build_dir}" INTERFACE_COMPILE_DEFINITIONS ZLIBNG_NATIVE_API)
    foreach(config IN LISTS CMAKE_CONFIGURATION_TYPES)
        string(TOUPPER "${config}" config_upper)
        set_property(TARGET pingz_zlibng PROPERTY IMPORTED_LOCATION_${config_upper}
            "${zlibng_build_dir}/${config}/libz-ng.a")
    endforeach()
    add_dependencies(pingz_zlibng pingz_zlibng_project)
    set(zlibng_target pingz_zlibng)
elseif(TARGET zlib-ng::zlib)
    if(ZLIBNG_DIR)
        message(FATAL_ERROR "The parent project already defines zlib-ng::zlib. Clear ZLIBNG_DIR and "
            "configure the parent to provide zlib-ng 2.4 or later with ZLIB_COMPAT=OFF.")
    endif()
    message(STATUS "pingz uses the zlib-ng of the parent project")
elseif(ZLIBNG_DIR)
    add_subdirectory("${ZLIBNG_DIR}" zlib-ng EXCLUDE_FROM_ALL)
else()
    if(NOT isolate_zlibng)
        find_package(zlib-ng 2.4 CONFIG QUIET)
    endif()
    if(isolate_zlibng OR NOT zlib-ng_FOUND)
        include(FetchContent)
        FetchContent_Declare(zlib-ng ${zlibng_git})
        FetchContent_MakeAvailable(zlib-ng)
    endif()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_compile_definitions(_GNU_SOURCE) # for sched_getaffinity. Set here, so that it does not apply to zlib-ng.
endif()

if(EMSCRIPTEN)
    enable_testing()
    add_subdirectory(wasm)
    return()
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# The same program, with the options and habits of pigz and of gzip
set(targets pingz gingz)
foreach(program ${targets})
    add_executable(${program} pingz.c pz_bgzf.c pz_deflate.c pz_file.c pz_format.c pz_inflate.c pz_lzw.c pz_ring.c)
    target_compile_definitions(${program} PRIVATE PINGZ_VERSION="${PROJECT_VERSION}")
    target_link_libraries(${program} PRIVATE ${zlibng_target} Threads::Threads)
endforeach()
target_compile_definitions(gingz PRIVATE PINGZ_LIKE_GZIP)
if(PINGZ_LIBRARY)
    add_library(libpingz ${PINGZ_LIBRARY} pz_library.c pz_stream.c pz_bgzf.c pz_deflate.c pz_format.c pz_inflate.c pz_ring.c)
    set_target_properties(libpingz PROPERTIES OUTPUT_NAME pingz PREFIX lib PUBLIC_HEADER pingz.h
        C_VISIBILITY_PRESET hidden WINDOWS_EXPORT_ALL_SYMBOLS ON)
    target_include_directories(libpingz INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(libpingz PRIVATE ${zlibng_target} Threads::Threads)
    if(isolate_zlibng)
        # Otherwise, a program that has its own zlib-ng would replace the one in the library
        target_link_options(libpingz PRIVATE -Wl,--exclude-libs,ALL)
    endif()
    list(APPEND targets libpingz)
endif()
foreach(target ${targets})
    target_compile_options(${target} PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>)
endforeach()

include(GNUInstallDirs)
install(TARGETS ${targets})

if(PINGZ_TESTS)
    enable_testing()
    add_executable(test_nifti test/nifti.c pz_format.c)
    target_include_directories(test_nifti PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(test_nifti PRIVATE ${zlibng_target})
    add_test(NAME nifti COMMAND test_nifti)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(test_processors test/processors.c)
        target_include_directories(test_processors PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        add_test(NAME processors COMMAND test_processors)
    endif()
    if(PINGZ_LIBRARY)
        add_executable(test_library test/library.c)
        target_link_libraries(test_library PRIVATE libpingz)
        if(isolate_zlibng)
            target_compile_definitions(test_library PRIVATE TEST_OWN_ZLIBNG)
        endif()
        add_test(NAME library COMMAND test_library)
    endif()
    foreach(name roundtrip options)
        add_test(NAME ${name} COMMAND ${CMAKE_COMMAND} -DPINGZ=$<TARGET_FILE:pingz>
            -DGINGZ=$<TARGET_FILE:gingz>
            -DWORK=${CMAKE_CURRENT_BINARY_DIR}/${name} -P ${CMAKE_CURRENT_SOURCE_DIR}/test/${name}.cmake)
    endforeach()
endif()
