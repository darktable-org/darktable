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

set(raw "${CMAKE_CURRENT_SOURCE_DIR}/integration/images/hlrecovery.arw")
set(xmp "${CMAKE_CURRENT_SOURCE_DIR}/integration/0183-sigmoid-sdr-follow/sigmoid-sdr-follow.xmp")
if(EXISTS "${raw}" AND EXISTS "${xmp}")
  set(export_args "-DCLI=$<TARGET_FILE:darktable-cli>" "-DDATADIR=${DARKTABLE_DATADIR}"
                  "-DMODULEDIR=${DARKTABLE_LIBDIR}" "-DRAW=${raw}" "-DXMP=${xmp}")
  if(TARGET PkgConfig::UltraHDR)
    find_program(DJPEG_EXECUTABLE djpeg)
    find_program(ULTRAHDR_APP_EXECUTABLE ultrahdr_app)
    if(DJPEG_EXECUTABLE AND ULTRAHDR_APP_EXECUTABLE)
      add_test(NAME test_ultrahdr_jpeg
               COMMAND "${CMAKE_COMMAND}" ${export_args}
                       "-DDJPEG=${DJPEG_EXECUTABLE}" "-DUHDR=${ULTRAHDR_APP_EXECUTABLE}"
                       -P "${CMAKE_CURRENT_SOURCE_DIR}/test-ultrahdr-jpeg.cmake")
    endif()
  endif()
  if(libheif_FOUND AND NOT CMAKE_CROSSCOMPILING AND libheif_VERSION VERSION_GREATER_EQUAL 1.23)
    find_program(HEIF_INFO_EXECUTABLE heif-info)
    find_program(HEIF_ENC_EXECUTABLE heif-enc)
    # the macOS 15 SDK can also be used to build for older systems
    if(HAVE_HEIF_GAIN_MAP AND HEIF_INFO_EXECUTABLE AND CMAKE_HOST_SYSTEM_VERSION VERSION_GREATER_EQUAL 24)
      add_test(NAME test_heic_gainmap
               COMMAND "${CMAKE_COMMAND}" ${export_args} "-DINFO=${HEIF_INFO_EXECUTABLE}"
                       -P "${CMAKE_CURRENT_SOURCE_DIR}/test-heic-gainmap.cmake")
    endif()
    if(HEIF_INFO_EXECUTABLE AND HEIF_ENC_EXECUTABLE)
      execute_process(COMMAND "${HEIF_ENC_EXECUTABLE}" --list-encoders
                      OUTPUT_VARIABLE heif_encoders ERROR_QUIET)
      if(heif_encoders MATCHES "x265")
        add_test(NAME test_heic_export
                 COMMAND "${CMAKE_COMMAND}" ${export_args} "-DINFO=${HEIF_INFO_EXECUTABLE}"
                         -P "${CMAKE_CURRENT_SOURCE_DIR}/test-heic-export.cmake")
      endif()
    endif()
  endif()
  if(HAVE_AVIF_GAIN_MAP)
    find_program(AVIFDEC_EXECUTABLE avifdec)
    find_program(AVIFGAINMAP_EXECUTABLE avifgainmaputil)
    if(AVIFDEC_EXECUTABLE AND AVIFGAINMAP_EXECUTABLE)
      add_test(NAME test_avif_gainmap
               COMMAND "${CMAKE_COMMAND}" ${export_args}
                       "-DDECODER=${AVIFDEC_EXECUTABLE}" "-DGAINMAP=${AVIFGAINMAP_EXECUTABLE}"
                       -P "${CMAKE_CURRENT_SOURCE_DIR}/test-avif-gainmap.cmake")
    endif()
  endif()
endif()
