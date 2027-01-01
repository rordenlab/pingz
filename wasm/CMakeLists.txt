# Without threads, files or imports, so that JavaScript can use it without the Emscripten runtime
add_executable(pingz pz_wasm.c)
set_target_properties(pingz PROPERTIES SUFFIX .wasm)
target_link_libraries(pingz PRIVATE ${zlibng_target})
target_compile_options(pingz PRIVATE -Wall -Wextra)
target_link_options(pingz PRIVATE -O3 --no-entry -sSTANDALONE_WASM -sFILESYSTEM=0 -sMALLOC=emmalloc
    -sSTACK_SIZE=65536 -sINITIAL_MEMORY=1MB)

if(PINGZ_TESTS)
    find_program(NODE node REQUIRED)
    add_test(NAME wasm COMMAND ${NODE} ${CMAKE_CURRENT_SOURCE_DIR}/test.mjs $<TARGET_FILE:pingz>)
endif()
