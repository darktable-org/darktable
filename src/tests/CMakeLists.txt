include_directories("${CMAKE_CURRENT_BINARY_DIR}/../")

add_executable(darktable-test-variables variables.c)
target_link_libraries(darktable-test-variables lib_darktable)

if(WIN32)
    # This tester sets up a darktable instance (of sorts). Hence it expects libraries at ../lib/darktable
    # Easiest way to comply with this on Windows: Put tester executable in same directory as darktable executable
    set_target_properties(darktable-test-variables PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${DARKTABLE_BINDIR}
    )
endif(WIN32)

add_subdirectory(unittests)

if(TARGET PkgConfig::UltraHDR)
  find_program(DJPEG_EXECUTABLE djpeg)
  find_program(ULTRAHDR_APP_EXECUTABLE ultrahdr_app)
  set(raw "${CMAKE_CURRENT_SOURCE_DIR}/integration/images/hlrecovery.arw")
  set(xmp "${CMAKE_CURRENT_SOURCE_DIR}/integration/0183-sigmoid-sdr-follow/sigmoid-sdr-follow.xmp")
  if(DJPEG_EXECUTABLE AND ULTRAHDR_APP_EXECUTABLE AND EXISTS "${raw}" AND EXISTS "${xmp}")
    add_test(NAME test_ultrahdr_jpeg
             COMMAND "${CMAKE_COMMAND}" "-DCLI=$<TARGET_FILE:darktable-cli>"
                     "-DDATADIR=${DARKTABLE_DATADIR}" "-DMODULEDIR=${DARKTABLE_LIBDIR}"
                     "-DDJPEG=${DJPEG_EXECUTABLE}" "-DUHDR=${ULTRAHDR_APP_EXECUTABLE}"
                     "-DRAW=${raw}" "-DXMP=${xmp}"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/test-ultrahdr-jpeg.cmake")
  endif()
endif()
