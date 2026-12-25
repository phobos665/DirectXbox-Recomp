# kernel_virtual_memory -- NtAllocateVirtualMemory hands out whole pages, and
# NtFreeVirtualMemory lifts a protection the title left on them. Calls the
# bridge as lifted code does, on a tiny made-up image. Windows only
# (VirtualQuery on plain host pages); no game files.

add_executable(kernel_virtual_memory_test test_main.c)
target_include_directories(kernel_virtual_memory_test PRIVATE ${CMAKE_SOURCE_DIR}/src/kernel)
target_link_libraries(kernel_virtual_memory_test PRIVATE xboxrecomp)

add_test(NAME kernel_virtual_memory COMMAND kernel_virtual_memory_test)
