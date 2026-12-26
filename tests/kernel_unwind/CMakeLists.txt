# kernel_unwind -- RtlUnwind runs the handlers on whatever stack the
# caller is on. Portable; no game files.

add_executable(kernel_unwind_test test_main.c)
target_include_directories(kernel_unwind_test PRIVATE ${CMAKE_SOURCE_DIR}/src/kernel)
target_link_libraries(kernel_unwind_test PRIVATE xboxrecomp)

add_test(NAME kernel_unwind COMMAND kernel_unwind_test)
