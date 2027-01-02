add_cmocka_mock_test(test_filmicrgb
                     SOURCES test_filmicrgb.c ../util/testimg.c
                     LINK_LIBRARIES lib_darktable cmocka)

add_cmocka_test(test_lut3d_bounds
                SOURCES test_lut3d_bounds.c
                LINK_LIBRARIES lib_darktable cmocka)

add_cmocka_test(test_colorin_hsm
                SOURCES test_colorin_hsm.c
                LINK_LIBRARIES lib_darktable cmocka)

add_cmocka_test(test_rawdenoise
                SOURCES test_rawdenoise.c
                LINK_LIBRARIES lib_darktable cmocka)

add_cmocka_test(test_colorin_rgb
                SOURCES test_colorin_rgb.c
                LINK_LIBRARIES lib_darktable cmocka)

add_cmocka_test(test_colorout
                SOURCES test_colorout.c
                LINK_LIBRARIES lib_darktable cmocka)
target_compile_definitions(test_colorout PRIVATE
    COLOROUT_TEST_DATADIR="${CMAKE_BINARY_DIR}/share/darktable"
    COLOROUT_TEST_MODULEDIR="${CMAKE_BINARY_DIR}/${CMAKE_INSTALL_LIBDIR}/darktable")

add_cmocka_test(test_gamut_marks
                SOURCES test_gamut_marks.c
                LINK_LIBRARIES lib_darktable cmocka)
target_compile_definitions(test_gamut_marks PRIVATE
    GAMUT_MARKS_TEST_DATADIR="${CMAKE_BINARY_DIR}/share/darktable"
    GAMUT_MARKS_TEST_MODULEDIR="${CMAKE_BINARY_DIR}/${CMAKE_INSTALL_LIBDIR}/darktable")

if(USE_OPENCL)
    target_compile_definitions(test_colorin_rgb PRIVATE
        COLORIN_TEST_DATADIR="${CMAKE_BINARY_DIR}/share/darktable"
        COLORIN_TEST_MODULEDIR="${CMAKE_BINARY_DIR}/lib/darktable")
    add_test(NAME test_colorin_rgb_opencl COMMAND test_colorin_rgb --opencl)
    set_tests_properties(test_colorin_rgb_opencl PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME test_colorout_opencl COMMAND test_colorout --opencl)
    set_tests_properties(test_colorout_opencl PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Windows: libs have to be copied next to the executable
if(WIN32)
    _copy_required_library(test_filmicrgb lib_darktable)
    _copy_required_library(test_lut3d_bounds lib_darktable)
    _copy_required_library(test_colorin_hsm lib_darktable)
    _copy_required_library(test_colorin_rgb lib_darktable)
    _copy_required_library(test_colorout lib_darktable)
    _copy_required_library(test_gamut_marks lib_darktable)
    _copy_required_library(test_rawdenoise lib_darktable)
endif(WIN32)
