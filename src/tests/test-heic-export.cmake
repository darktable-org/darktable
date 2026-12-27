cmake_minimum_required(VERSION 3.18)

string(RANDOM suffix)
set(work "${CMAKE_CURRENT_BINARY_DIR}/test-heic-${suffix}")
file(MAKE_DIRECTORY "${work}")

execute_process(COMMAND "${CLI}" "${RAW}" "${XMP}" "${work}/pq.HEIC"
                --width 513 --height 513 --icc-type PQ_REC2020 --pq-peak 1000
                --apply-custom-presets false --core --disable-opencl -t 4
                --datadir "${DATADIR}" --moduledir "${MODULEDIR}"
                --configdir "${work}/config" --cachedir "${work}/cache"
                --conf plugins/imageio/format/heif/bitdepth=8 RESULT_VARIABLE result)
if(NOT result STREQUAL "0")
  message(FATAL_ERROR "HEIC export failed in ${work}")
endif()

execute_process(COMMAND "${INFO}" "${work}/pq.heic" OUTPUT_VARIABLE info RESULT_VARIABLE result)
if(NOT result STREQUAL "0" OR NOT info MATCHES "bit depth: 10"
   OR NOT info MATCHES "transfer characteristics: 16" OR NOT info MATCHES "MaxCLL=[1-9]")
  message(FATAL_ERROR "unexpected PQ output in ${work}: ${info}")
endif()
file(REMOVE_RECURSE "${work}")
