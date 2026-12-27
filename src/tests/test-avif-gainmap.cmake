cmake_minimum_required(VERSION 3.18)

string(RANDOM suffix)
set(work "${CMAKE_CURRENT_BINARY_DIR}/test-avif-${suffix}")
file(MAKE_DIRECTORY "${work}")

function(run)
  execute_process(COMMAND ${ARGV} WORKING_DIRECTORY "${work}" RESULT_VARIABLE result)
  if(NOT result STREQUAL "0")
    message(FATAL_ERROR "${ARGV} failed (${result}) in ${work}")
  endif()
endfunction()

foreach(enabled FALSE TRUE)
  run("${CLI}" "${RAW}" "${XMP}" "${work}/${enabled}.avif"
      --width 513 --height 513 --icc-type SRGB --pq-peak 1000
      --apply-custom-presets false --core --disable-opencl -t 4
      --datadir "${DATADIR}" --moduledir "${MODULEDIR}"
      --configdir "${work}/config" --cachedir "${work}/cache"
      --conf "plugins/imageio/format/avif/gainmap=${enabled}")
  run("${DECODER}" "${enabled}.avif" "${enabled}.y4m")
endforeach()

run("${CMAKE_COMMAND}" -E compare_files FALSE.y4m TRUE.y4m)
execute_process(COMMAND "${GAINMAP}" printmetadata "${work}/TRUE.avif"
                OUTPUT_VARIABLE info RESULT_VARIABLE result)
if(NOT result STREQUAL "0" OR NOT info MATCHES "Alternate headroom: *([0-9.]+)" OR NOT CMAKE_MATCH_1 GREATER 0)
  message(FATAL_ERROR "missing alternate HDR headroom in ${work}: ${info}")
endif()
run("${GAINMAP}" tonemap TRUE.avif hdr.png --headroom 5 --cicp-output 9/16/9 -d 12)
file(REMOVE_RECURSE "${work}")
