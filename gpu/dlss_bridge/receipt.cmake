# Writes bridge-build.json beside PLUGIN: the hashes of PLUGIN, HELPER and the sources of both.
get_filename_component(gpu "${CMAKE_CURRENT_LIST_DIR}" DIRECTORY)
file(GLOB sources RELATIVE "${gpu}" "${CMAKE_CURRENT_LIST_DIR}/*.cpp" "${CMAKE_CURRENT_LIST_DIR}/*.h"
    "${CMAKE_CURRENT_LIST_DIR}/CMakeLists.txt" "${CMAKE_CURRENT_LIST_DIR}/receipt.cmake"
    "${gpu}/shim/order1886_*.h")
set(source_lines "")
foreach(name IN LISTS sources)
    file(SHA256 "${gpu}/${name}" hash)
    list(APPEND source_lines "    \"gpu/${name}\": \"${hash}\"")
endforeach()
set(dll_lines "")
foreach(dll IN ITEMS "${PLUGIN}" "${HELPER}")
    file(SHA256 "${dll}" hash)
    get_filename_component(name "${dll}" NAME)
    list(APPEND dll_lines "    \"${name}\": \"${hash}\"")
endforeach()
string(REPLACE ";" ",\n" source_lines "${source_lines}")
string(REPLACE ";" ",\n" dll_lines "${dll_lines}")
get_filename_component(folder "${PLUGIN}" DIRECTORY)
file(WRITE "${folder}/bridge-build.json"
    "{\n  \"sources\": {\n${source_lines}\n  },\n  \"dlls\": {\n${dll_lines}\n  }\n}\n")
