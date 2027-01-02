# Usage: cmake -DPINGZ=<executable> -DWORK=<scratch directory> -P roundtrip.cmake

file(REMOVE_RECURSE ${WORK})
file(MAKE_DIRECTORY ${WORK})
cmake_minimum_required(VERSION 3.18)
unset(ENV{GZIP}) # default options for the tools
unset(ENV{PIGZ})
find_program(GZIP gzip)
find_program(PIGZ pigz)

# Run a command with stdin and stdout as files; the exit status must be zero or non-zero as expected
function(run expect input output)
    execute_process(COMMAND ${ARGN} INPUT_FILE ${WORK}/${input} OUTPUT_FILE ${WORK}/${output}
        RESULT_VARIABLE result ERROR_VARIABLE errors)
    # After a crash, the result is text
    if((expect STREQUAL "ok" AND NOT result EQUAL 0) OR (expect STREQUAL "fail" AND NOT result MATCHES "^[1-9]")
       OR errors MATCHES "AddressSanitizer|runtime error")
        message(SEND_ERROR "expected ${expect}, got ${result}: ${ARGN} < ${input}\n${errors}")
    endif()
endfunction()

function(same first second)
    file(SHA256 ${WORK}/${first} first_hash)
    file(SHA256 ${WORK}/${second} second_hash)
    if(NOT first_hash STREQUAL second_hash)
        message(SEND_ERROR "${first} and ${second} differ")
    endif()
endfunction()

# 64 blocks of 32K. A zlib-ng stream that is reset and given a dictionary hashes the dictionary's end
# (YZW) together with a leftover byte, the first of the block it compressed before. If that is X, it
# loses the older match for the phrase, so output would depend on which thread compressed what.
set(phrase "YZWXabcdefghijklmnop")
string(RANDOM LENGTH 16000 RANDOM_SEED 1 ALPHABET "abcdefghijklmnopqrstuvwxyz" noise1)
string(RANDOM LENGTH 16723 RANDOM_SEED 2 ALPHABET "abcdefghijklmnopqrstuvwxyz" noise2)
set(text "")
foreach(i RANGE 1 32)
    foreach(first X Q)
        string(APPEND text "${first} ${phrase}${noise1}${phrase}${noise2}YZW")
    endforeach()
endforeach()
file(WRITE ${WORK}/empty "")
file(WRITE ${WORK}/byte "x")
file(WRITE ${WORK}/blocks "${text}")

foreach(name empty byte blocks)
    foreach(level 0 1 6 9)
        run(ok ${name} ${name}.gz ${PINGZ} -${level})
        run(ok ${name}.gz ${name}.out ${PINGZ} -d)
        same(${name} ${name}.out)
        foreach(tool ${GZIP} ${PIGZ})
            if(NOT tool)
                continue()
            endif()
            run(ok ${name}.gz ${name}.out ${tool} -dc)
            same(${name} ${name}.out)
        endforeach()
    endforeach()
endforeach()

# Output must not depend on the number of threads. With -R, blocks can only be cut short if they are over 32K.
foreach(mode "" --dependent "-R;-b;64" "-R;--dependent;-b;64")
    set(options -b 32 ${mode})
    run(ok blocks serial.gz ${PINGZ} ${options} -p 1)
    run(ok serial.gz blocks.out ${PINGZ} -d -p 8)
    same(blocks blocks.out)
    foreach(threads 2 14)
        run(ok blocks threads.gz ${PINGZ} ${options} -p ${threads})
        same(serial.gz threads.gz)
    endforeach()
endforeach()

# With -R, a change at the start must not affect the end, except for the 8 bytes of the trailer
file(WRITE ${WORK}/changed "x${text}")
foreach(name blocks changed)
    run(ok ${name} ${name}.gz ${PINGZ} -R -b 64)
    file(SIZE ${WORK}/${name}.gz size)
    math(EXPR offset "${size} - 500000")
    file(READ ${WORK}/${name}.gz ${name}_end OFFSET ${offset} LIMIT 499992 HEX)
endforeach()
if(NOT blocks_end STREQUAL changed_end)
    message(SEND_ERROR "-R: the output after a change differs")
endif()

# Without independent blocks, threads search for the start of a deflate block and decompress without knowing what it
# refers to. The second member is stored and contains blocks that must not be used.
string(RANDOM LENGTH 600000 RANDOM_SEED 3 ALPHABET "abcd" letters)
string(REPEAT "${letters}" 8 letters)
file(WRITE ${WORK}/letters "${letters}")
run(ok letters letters.gz ${PINGZ} --dependent -b 8192)
run(ok letters.gz stored.gz ${PINGZ} -0 --dependent)
execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${WORK}/letters.gz ${WORK}/stored.gz ${WORK}/letters.gz
    OUTPUT_FILE ${WORK}/members.gz)
execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${WORK}/letters ${WORK}/letters.gz ${WORK}/letters
    OUTPUT_FILE ${WORK}/members)
foreach(threads 3 8)
    run(ok members.gz members.out ${PINGZ} -d -p ${threads})
    same(members members.out)
endforeach()

# Stored data that contains markers must not be cut there
run(ok blocks marked.gz ${PINGZ} -b 32)
run(ok marked.gz stored.gz ${PINGZ} -0 -b 32)
foreach(threads 1 4)
    run(ok stored.gz stored.out ${PINGZ} -d -p ${threads})
    same(marked.gz stored.out)
endforeach()

# BGZF. Compressed data does not get smaller, so that it needs stored blocks.
foreach(name empty byte blocks marked.gz)
    foreach(level 1 6)
        run(ok ${name} bgzf.gz ${PINGZ} --bgzf -${level} -p 1)
        run(ok ${name} threads.gz ${PINGZ} --bgzf -${level} -p 8)
        same(bgzf.gz threads.gz)
        foreach(threads 1 8)
            run(ok bgzf.gz bgzf.out ${PINGZ} -d -p ${threads})
            same(${name} bgzf.out)
        endforeach()
    endforeach()
endforeach()

# Another kind of member between two BGZF files
run(ok blocks bgzf.gz ${PINGZ} --bgzf)
execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${WORK}/bgzf.gz ${WORK}/byte.gz ${WORK}/bgzf.gz OUTPUT_FILE ${WORK}/members.gz)
file(WRITE ${WORK}/members "${text}x${text}")
run(ok members.gz members.out ${PINGZ} -d -p 8)
same(members members.out)

# The rest of a BGZF file after a damaged header must not count as trailing junk
execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${WORK}/bgzf.gz ${WORK}/byte ${WORK}/bgzf.gz OUTPUT_FILE ${WORK}/members.gz)
run(fail members.gz out ${PINGZ} -d -p 1)
run(fail members.gz out ${PINGZ} -d -p 8)

# Concatenated members
execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${WORK}/byte.gz ${WORK}/blocks.gz ${WORK}/byte.gz
    OUTPUT_FILE ${WORK}/members.gz)
run(ok members.gz members.out ${PINGZ} -d)
file(WRITE ${WORK}/members "x${text}x")
same(members members.out)

# Another program must be able to read zip files
run(ok blocks blocks.zip ${PINGZ} --zip -b 32 -p 4 --alias zipped)
execute_process(COMMAND ${CMAKE_COMMAND} -E tar xf blocks.zip WORKING_DIRECTORY ${WORK})
same(blocks zipped)
run(ok blocks.zip blocks.out ${PINGZ} -d -p 4)
same(blocks blocks.out)

# Both threads and a single thread must agree on the checksum of zlib files
run(ok blocks blocks.zz ${PINGZ} --zlib -b 32 -p 4)
foreach(threads 1 4)
    run(ok blocks.zz blocks.out ${PINGZ} -d -p ${threads})
    same(blocks blocks.out)
endforeach()

# A second member with a damaged header is an error and not trailing junk
execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${WORK}/byte.gz ${CMAKE_CURRENT_LIST_DIR}/damaged.gz
    OUTPUT_FILE ${WORK}/members.gz)
run(fail members.gz out ${PINGZ} -d)
run(fail members.gz out ${PINGZ} -dcf)
