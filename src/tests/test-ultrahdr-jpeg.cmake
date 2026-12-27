cmake_minimum_required(VERSION 3.18)

string(RANDOM suffix)
set(work "${CMAKE_CURRENT_BINARY_DIR}/test-ultrahdr-${suffix}")
file(MAKE_DIRECTORY "${work}")

function(run)
  execute_process(COMMAND ${ARGV} WORKING_DIRECTORY "${work}" RESULT_VARIABLE result)
  if(NOT result STREQUAL "0")
    message(FATAL_ERROR "${ARGV} failed (${result}) in ${work}")
  endif()
endfunction()

foreach(enabled FALSE TRUE)
  run("${CLI}" "${RAW}" "${XMP}" "${work}/${enabled}.jpg"
      --width 1024 --height 1024 --icc-type SRGB --pq-peak 1000
      --apply-custom-presets false --core --disable-opencl -t 4
      --datadir "${DATADIR}" --moduledir "${MODULEDIR}"
      --configdir "${work}/config" --cachedir "${work}/cache"
      --conf "plugins/imageio/format/jpeg/ultrahdr=${enabled}")
  run("${DJPEG}" -rgb -outfile "${enabled}.ppm" "${enabled}.jpg")
endforeach()

run("${CMAKE_COMMAND}" -E compare_files FALSE.ppm TRUE.ppm)
execute_process(COMMAND "${UHDR}" -m 1 -j "${work}/TRUE.jpg" -P
                OUTPUT_VARIABLE info RESULT_VARIABLE result)
if(NOT result STREQUAL "0" OR NOT info MATCHES "hdrCapacityMax ([0-9.]+)" OR NOT CMAKE_MATCH_1 GREATER 1)
  message(FATAL_ERROR "missing HDR headroom in ${work}: ${info}")
endif()
# the 1000 nit target is 4.93 times SDR white. allow for metadata rounding
if(NOT info MATCHES "maxContentBoost ([0-9.]+)" OR CMAKE_MATCH_1 GREATER 5)
  message(FATAL_ERROR "excessive gain range in ${work}: ${info}")
endif()
run("${UHDR}" -m 1 -j TRUE.jpg -o 2 -O 5 -z hdr.raw)
file(SIZE "${work}/hdr.raw" bytes)
if(bytes EQUAL 0)
  message(FATAL_ERROR "empty HDR decode in ${work}")
endif()
file(REMOVE_RECURSE "${work}")
