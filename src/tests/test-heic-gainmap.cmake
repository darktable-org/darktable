cmake_minimum_required(VERSION 3.18)

string(RANDOM suffix)
set(work "${CMAKE_CURRENT_BINARY_DIR}/test-heic-gainmap-${suffix}")
file(MAKE_DIRECTORY "${work}")

# an odd width exercises the clean aperture of the primary image and the map
foreach(depth 8 10 12)
  set(file "${work}/base-${depth}.heic")
  execute_process(COMMAND "${CLI}" "${RAW}" "${XMP}" "${file}"
                  --width 513 --height 513 --icc-type SRGB --pq-peak 1000
                  --apply-custom-presets false --core --disable-opencl -t 4
                  --datadir "${DATADIR}" --moduledir "${MODULEDIR}"
                  --configdir "${work}/config" --cachedir "${work}/cache"
                  --conf plugins/imageio/format/heif/gainmap=true
                  --conf plugins/imageio/format/heif/bitdepth=${depth}
                  --conf plugins/imageio/format/heif/compression_type=1 RESULT_VARIABLE result)
  if(depth EQUAL 12)
    if(NOT result STREQUAL "1" OR EXISTS "${file}")
      message(FATAL_ERROR "unsupported gain map depth did not fail cleanly in ${work}")
    endif()
    continue()
  endif()
  if(NOT result STREQUAL "0")
    message(FATAL_ERROR "HEIC gain map export failed for ${depth} bits in ${work}")
  endif()

  execute_process(COMMAND "${INFO}" "${file}" OUTPUT_VARIABLE info RESULT_VARIABLE result)
  if(NOT result STREQUAL "0" OR NOT info MATCHES "tmap" OR NOT info MATCHES "image: 513x342"
     OR NOT info MATCHES "bit depth: ${depth}" OR NOT info MATCHES "transfer characteristics: 13")
    message(FATAL_ERROR "unexpected HEIC base image or missing gain map in ${work}: ${info}")
  endif()
endforeach()
file(REMOVE_RECURSE "${work}")
