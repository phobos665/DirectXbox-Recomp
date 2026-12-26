# kernel_file_shared_handle -- two threads use one file handle, each at its own
# offset, on either file backend. No game files.

add_executable(kernel_file_shared_handle_test test_main.c)
target_include_directories(kernel_file_shared_handle_test PRIVATE ${CMAKE_SOURCE_DIR}/src/kernel)
target_link_libraries(kernel_file_shared_handle_test PRIVATE xboxrecomp)

add_test(NAME kernel_file_shared_handle COMMAND kernel_file_shared_handle_test)
