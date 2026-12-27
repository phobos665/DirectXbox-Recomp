# win32_waits -- waits on events and semaphores: the real ones on Windows,
# src/platform's elsewhere. Both must answer the same. No game files.

add_executable(win32_waits_test test_main.c)
target_link_libraries(win32_waits_test PRIVATE platform)

add_test(NAME win32_waits COMMAND win32_waits_test)
