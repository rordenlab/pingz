# Usage: cmake -DPINGZ=<executable> -DWORK=<scratch directory> -P options.cmake
#
# Runs each command in a directory with the files below and checks the exit status, which files appear and
# disappear, and their content. If pigz is installed it must behave in the same way, which also checks the table.

cmake_minimum_required(VERSION 3.18)
unset(ENV{GZIP}) # default options for the tools
unset(ENV{PIGZ})
find_program(PIGZ pigz)
string(REPEAT "All files in this test have the same content. " 2000 content)

# status (0 or 1) | files added (+) and removed (-) | arguments
set(cases
    "0|+one.gz|-k one"
    "0||-c one"
    "0|+one.gz +two.gz -one -two|one -9 two"
    "0|+one.gz -one|-b32 -p3 one"
    "0|+one.gz -one|--blocksize 960 --no-time -n -f -6 one"
    "0|+one.gz -one|-11 -q one"
    "0|+one.gz -one|-R -Y one"
    "0|+one.gz -one|-U --best one"
    "0|+one.gz -one|-C comment one"
    "0|+one.xyz -one|-S .xyz one"
    "0|+one.zip|-K -A alias -k one"
    "1|+one.zz|-zk -C comment one"
    "0|+entry -zipped.zip|-dN zipped.zip"
    "1|+several|-d several.zip"
    "0||-l zipped.zip"
    "0||-ltv zipped.zip"
    "0|+old -old.Z|-d old.Z"
    "0||-ltv old.Z"
    "1||-t cut.Z"
    "0|+dir/three.gz -dir/three|-r dir"
    "1||dir"
    "1|+one.gz -one|missing one"
    "0||packed.gz"
    "0|+packed.gz.gz -packed.gz|-f packed.gz"
    "0|+packed -packed.gz|-d packed"
    "0|+original -packed.gz|-dN packed.gz"
    "1||-dN nosuffix"
    "0|+archive.tar -archive.tgz|-d archive.tgz"
    "1||-d one"
    "1||-d empty.gz"
    "1||-d short.gz"
    "0|+junk -junk.gz|-d junk.gz"
    "0||-dcf one"
    "0||-t packed.gz"
    "1||-t checksum.gz"
    "0||-lv packed.gz"
    "1||taken"
    "0|-taken|-f taken"
    "0|+--dash.gz ---dash|-- --dash"
    "1||-Q one"
    "1||--nonsense one"
    "1||-b 31 one"
    "1||-10 one"
    "1||-12 one"
)

function(prepare dir)
    file(REMOVE_RECURSE ${dir})
    file(MAKE_DIRECTORY ${dir}/dir)
    foreach(name one two dir/three taken --dash)
        file(WRITE ${dir}/${name} "${content}")
    endforeach()
    file(WRITE ${dir}/empty.gz "")
    file(COPY ${WORK}/inputs/ DESTINATION ${dir})
    file(CREATE_LINK dir ${dir}/link SYMBOLIC RESULT ignored)
endfunction()

# Fixed inputs, made by pingz itself
file(REMOVE_RECURSE ${WORK})
file(MAKE_DIRECTORY ${WORK}/inputs)
file(WRITE ${WORK}/original "${content}")
execute_process(COMMAND ${PINGZ} -k original WORKING_DIRECTORY ${WORK} RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "cannot create test files: ${result}")
endif()
foreach(name packed.gz archive.tgz taken.gz nosuffix)
    configure_file(${WORK}/original.gz ${WORK}/inputs/${name} COPYONLY)
endforeach()
# Zip files from another program, with one entry and with two
file(WRITE ${WORK}/entry "${content}")
file(WRITE ${WORK}/two "${content}")
execute_process(COMMAND ${CMAKE_COMMAND} -E tar cf inputs/zipped.zip --format=zip entry WORKING_DIRECTORY ${WORK})
execute_process(COMMAND ${CMAKE_COMMAND} -E tar cf inputs/several.zip --format=zip entry two WORKING_DIRECTORY ${WORK})
file(WRITE ${WORK}/text "not compressed")
execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${WORK}/original.gz ${WORK}/text OUTPUT_FILE ${WORK}/inputs/junk.gz)
# In these, pigz ignores data and removes the file
execute_process(COMMAND ${PINGZ} -zk original WORKING_DIRECTORY ${WORK})
execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${WORK}/original.zz ${WORK}/text OUTPUT_FILE ${WORK}/inputs/more.zz)
execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${WORK}/original.gz ${CMAKE_CURRENT_LIST_DIR}/lzw.Z OUTPUT_FILE ${WORK}/inputs/mixed.gz)
# Uses 9 to 11 bits, and clears the table
configure_file(${CMAKE_CURRENT_LIST_DIR}/lzw.Z ${WORK}/inputs/old.Z COPYONLY)
configure_file(${CMAKE_CURRENT_LIST_DIR}/truncated.Z ${WORK}/inputs/cut.Z COPYONLY)
configure_file(${CMAKE_CURRENT_LIST_DIR}/truncated.gz ${WORK}/inputs/short.gz COPYONLY)
configure_file(${CMAKE_CURRENT_LIST_DIR}/checksum.gz ${WORK}/inputs/checksum.gz COPYONLY)

function(check tool case)
    string(REPLACE "|" ";" fields "${case}")
    list(GET fields 0 expected_status)
    list(GET fields 1 expected_changes)
    list(GET fields 2 arguments)
    separate_arguments(arguments UNIX_COMMAND "${arguments}")
    set(dir ${WORK}/run)
    prepare(${dir})
    file(GLOB_RECURSE before RELATIVE ${dir} ${dir}/*)
    # On a terminal, the tools would wait for an answer
    execute_process(COMMAND ${tool} ${arguments} WORKING_DIRECTORY ${dir} RESULT_VARIABLE status
        INPUT_FILE ${WORK}/text OUTPUT_FILE ${WORK}/stdout ERROR_VARIABLE errors)
    file(GLOB_RECURSE after RELATIVE ${dir} ${dir}/*)
    set(changes "")
    foreach(name ${after})
        if(NOT name IN_LIST before)
            string(APPEND changes " +${name}")
            set(created ${dir}/${name})
            if(name MATCHES "\\.(gz|bgz|xyz|zip|zz)$")
                set(unpack COMMAND ${PINGZ} -dc)
                if(name STREQUAL "packed.gz.gz")
                    list(APPEND unpack COMMAND ${PINGZ} -dc)
                endif()
                execute_process(${unpack} INPUT_FILE ${created} OUTPUT_FILE ${WORK}/unpacked)
                set(created ${WORK}/unpacked)
            endif()
            file(READ ${created} actual)
            if(NOT name MATCHES "(gzidx|gzi)$" AND NOT actual STREQUAL content)
                message(SEND_ERROR "${tool} ${arguments}: wrong content in ${name}")
            endif()
        endif()
    endforeach()
    foreach(name ${before})
        if(NOT name IN_LIST after)
            string(APPEND changes " -${name}")
        endif()
    endforeach()
    string(STRIP "${changes}" changes)
    if(status MATCHES "^[1-9]") # after a crash, it is text
        set(status 1)
    endif()
    if(errors MATCHES "AddressSanitizer|runtime error" OR NOT status EQUAL expected_status OR NOT changes STREQUAL expected_changes)
        message(SEND_ERROR "${tool} ${arguments}: status ${status}, files '${changes}', expected ${case}\n${errors}")
    endif()
endfunction()

foreach(case ${cases})
    check(${PINGZ} "${case}")
    if(PIGZ)
        file(READ ${WORK}/stdout listing)
        check(${PIGZ} "${case}")
        file(READ ${WORK}/stdout expected)
        if(case MATCHES "[|]-l" AND NOT listing STREQUAL expected)
            message(SEND_ERROR "${case}: listed\n${listing}expected\n${expected}")
        endif()
    endif()
endforeach()
# Not in pigz
check(${PINGZ} "0|+one.gz +one.gzidx -one|--index one")
check(${PINGZ} "0|+other.gzidx|-c --index=other.gzidx one")
check(${PINGZ} "1||--index=two one")
check(${PINGZ} "1||-f --index=one.gz one")
check(${PINGZ} "1||--index=other one two")
check(${PINGZ} "1||--index -c one")
check(${PINGZ} "1||--index --dependent one")
check(${PINGZ} "1||-Kc one two")
check(${PINGZ} "0|+one.bgz +one.bgz.gzi -one|--bgzf -S .bgz --index one")
check(${PINGZ} "1||--bgzf -b 64 one")
check(${PINGZ} "1|+more|-d more.zz")
check(${PINGZ} "1||-d mixed.gz")
if(IS_SYMLINK ${WORK}/run/link)
    check(${PINGZ} "1||-rf link") # pigz hangs
endif()
