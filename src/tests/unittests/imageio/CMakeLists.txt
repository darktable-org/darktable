# Export through the disk storage module: darktable started without GUI on
# an in-memory library, as darktable-cli does, with a few integration test
# images imported.
set(DT_TEST_IMAGES "${CMAKE_SOURCE_DIR}/src/tests/integration/images")

if(EXISTS "${DT_TEST_IMAGES}/mire1.cr2")
  add_cmocka_test(test_export_unique_filename
                  SOURCES test_export_unique_filename.c ../catalog/catalog_fixture.c
                  LINK_LIBRARIES lib_darktable cmocka)
  target_compile_definitions(test_export_unique_filename PRIVATE
    DT_TEST_DATADIR="${CMAKE_BINARY_DIR}/share/darktable"
    DT_TEST_MODULEDIR="${CMAKE_BINARY_DIR}/${CMAKE_INSTALL_LIBDIR}/darktable"
    DT_TEST_IMAGES="${DT_TEST_IMAGES}")
  target_include_directories(test_export_unique_filename PRIVATE
                             ${CMAKE_SOURCE_DIR}/src/tests/unittests/catalog)
  if(WIN32)
    _copy_required_library(test_export_unique_filename lib_darktable)
  endif(WIN32)
else()
  message(WARNING "test_export_unique_filename disabled: integration test images missing (git submodule)")
endif()
