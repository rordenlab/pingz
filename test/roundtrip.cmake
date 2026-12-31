# Usage: cmake -DPINGZ=<executable> -DWORK=<scratch directory> -P roundtrip.cmake

file(REMOVE_RECURSE ${WORK})
file(MAKE_DIRECTORY ${WORK})
find_program(GZIP gzip)
find_program(PIGZ pigz)

# Run a command with stdin and stdout as files; the exit status must be zero or non-zero as expected
function(run expect input output)
    execute_process(COMMAND ${ARGN} INPUT_FILE ${WORK}/${input} OUTPUT_FILE ${WORK}/${output}
        RESULT_VARIABLE result ERROR_VARIABLE errors)
    if((expect STREQUAL "ok" AND NOT result EQUAL 0) OR (expect STREQUAL "fail" AND result EQUAL 0))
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

# Several blocks of text that is neither trivially repetitive nor incompressible
string(RANDOM LENGTH 40000 RANDOM_SEED 1 noise)
set(text "")
foreach(i RANGE 1 80)
    math(EXPR start "(${i} * 7919) % 20000")
    string(SUBSTRING "${noise}" ${start} 20000 piece)
    string(APPEND text "${i} ${piece} ${piece}\n")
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
            run(ok ${name}.gz ${name}.out ${tool} -dc)
            same(${name} ${name}.out)
        endforeach()
    endforeach()
endforeach()

# Concatenated members
execute_process(COMMAND ${CMAKE_COMMAND} -E cat ${WORK}/byte.gz ${WORK}/blocks.gz ${WORK}/byte.gz
    OUTPUT_FILE ${WORK}/members.gz)
run(ok members.gz members.out ${PINGZ} -d)
file(WRITE ${WORK}/members "x${text}x")
same(members members.out)

run(fail blocks out ${PINGZ} -d)
