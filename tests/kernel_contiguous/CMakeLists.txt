# kernel_contiguous -- the contiguous arena serves an aligned request from a
# free block that starts off the alignment. Uses the real memory layout on a
# tiny made-up image. No game files.

add_executable(kernel_contiguous_test test_main.c)
target_include_directories(kernel_contiguous_test PRIVATE ${CMAKE_SOURCE_DIR}/src/kernel)
target_link_libraries(kernel_contiguous_test PRIVATE xboxrecomp)

add_test(NAME kernel_contiguous COMMAND kernel_contiguous_test)
