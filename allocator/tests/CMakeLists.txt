# Tests of N00Balloc. Run with `ctest --test-dir build/allocator --output-on-failure`, or run a test
#  binary directly (see NOOB_RUN) with a test name filter as argument.
#
# They run under the n00bloader, with ASLR disabled (for now)

set(NOOB_RUN setarch -R $<TARGET_FILE:n00bloader>)

function(noob_test name)
    add_executable(${name} ${ARGN})
    target_compile_options(${name} PRIVATE -fPIE -fno-builtin)
    target_link_options(${name} PRIVATE -pie)
    target_link_libraries(${name} nooballoc)
    add_test(NAME ${name} COMMAND ${NOOB_RUN} $<TARGET_FILE:${name}>)
endfunction()

noob_test(test_malloc test_malloc.cpp)
noob_test(test_threads test_threads.cpp)

# set up before N00Balloc, so torn down after it: linked after nooballoc (glibc sets libraries up in reverse order)
add_library(exit_helper SHARED exit_helper.cpp)
target_compile_options(exit_helper PRIVATE -fno-builtin)
target_link_libraries(test_malloc exit_helper)
