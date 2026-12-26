# kernel_data_exports -- the exports a title reads as variables have their own
# storage, and the two clocks run. Portable; no game files.

add_executable(kernel_data_exports_test test_main.c)
target_include_directories(kernel_data_exports_test PRIVATE ${CMAKE_SOURCE_DIR}/src/kernel)
target_link_libraries(kernel_data_exports_test PRIVATE xboxrecomp)

add_test(NAME kernel_data_exports COMMAND kernel_data_exports_test)
