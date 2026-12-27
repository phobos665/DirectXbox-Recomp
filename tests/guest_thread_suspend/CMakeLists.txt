# guest_thread_suspend -- with the guest lock on, a thread resumed and
# suspended at once parks itself instead of being stopped by the host in the
# middle of its start-up. No game files.

add_executable(guest_thread_suspend_test test_main.c)
target_include_directories(guest_thread_suspend_test PRIVATE
    ${CMAKE_SOURCE_DIR}/src/kernel)
target_link_libraries(guest_thread_suspend_test PRIVATE xboxrecomp)

add_test(NAME guest_thread_suspend COMMAND guest_thread_suspend_test)
