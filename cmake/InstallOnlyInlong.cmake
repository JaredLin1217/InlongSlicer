cmake_minimum_required(VERSION 3.13)

foreach(required_var SOURCE_ROOT BUILD_ROOT SLIC3R_APP_KEY OUTPUT_DIR)
    if(NOT DEFINED ${required_var} OR "${${required_var}}" STREQUAL "")
        message(FATAL_ERROR "Missing required variable: ${required_var}")
    endif()
endforeach()

if(NOT DEFINED CONFIG)
    set(CONFIG "")
endif()

file(TO_CMAKE_PATH "${SOURCE_ROOT}" SOURCE_ROOT)
file(TO_CMAKE_PATH "${BUILD_ROOT}" BUILD_ROOT)
file(TO_CMAKE_PATH "${OUTPUT_DIR}" OUTPUT_DIR)

set(expected_output_dir "${BUILD_ROOT}/${SLIC3R_APP_KEY}_InlongOnly")
if(NOT OUTPUT_DIR STREQUAL expected_output_dir)
    message(FATAL_ERROR "Refusing to write unexpected install_only_inlong output: ${OUTPUT_DIR}")
endif()

if(OUTPUT_DIR STREQUAL BUILD_ROOT OR OUTPUT_DIR STREQUAL "${BUILD_ROOT}/${SLIC3R_APP_KEY}")
    message(FATAL_ERROR "Refusing to remove protected build/install directory: ${OUTPUT_DIR}")
endif()

set(binary_dir "${BUILD_ROOT}/src/${CONFIG}")
if(NOT IS_DIRECTORY "${binary_dir}")
    set(binary_dir "${BUILD_ROOT}/src")
endif()
if(NOT IS_DIRECTORY "${binary_dir}")
    message(FATAL_ERROR "Cannot find build binary directory: ${binary_dir}")
endif()

set(resources_dir "${SOURCE_ROOT}/resources")
set(profiles_dir "${resources_dir}/profiles")
if(NOT IS_DIRECTORY "${resources_dir}" OR NOT IS_DIRECTORY "${profiles_dir}")
    message(FATAL_ERROR "Cannot find source resources/profiles directory")
endif()

function(inlong_only_patch_guide_js guide_js)
    if(NOT EXISTS "${guide_js}")
        return()
    endif()

    file(READ "${guide_js}" guide_content)
    set(guide_original "${guide_content}")
    if(guide_content MATCHES "INLONG_ONLY_GUIDE_VENDOR_ORDER")
        return()
    endif()

    string(REPLACE
        "\t// INLONG ensure list correctly ordered\n\tpModel = pModel.sort((a, b)=>(a[\"vendor\"].localeCompare(b[\"vendor\"])))\n\tpModel = [ // move custom printers to top\n\t\t...pModel.filter(i=>i.vendor === \"Custom\"),\n\t\t...pModel.filter(i=>i.vendor !== \"Custom\")\n\t];"
        "\t// INLONG_ONLY_GUIDE_VENDOR_ORDER\n\tconst inlongOnlyVendorOrder = { \"INLONG\": 0, \"_Infinity3DP\": 1, \"Infinity3DP\": 1 }\n\tpModel = pModel\n\t\t.filter(i=>i.vendor !== \"Custom\")\n\t\t.sort((a, b)=>{\n\t\t\tlet orderA = Object.prototype.hasOwnProperty.call(inlongOnlyVendorOrder, a.vendor) ? inlongOnlyVendorOrder[a.vendor] : 99\n\t\t\tlet orderB = Object.prototype.hasOwnProperty.call(inlongOnlyVendorOrder, b.vendor) ? inlongOnlyVendorOrder[b.vendor] : 99\n\t\t\tif (orderA !== orderB)\n\t\t\t\treturn orderA - orderB\n\t\t\treturn a[\"vendor\"].localeCompare(b[\"vendor\"])\n\t\t})"
        guide_content
        "${guide_content}"
    )

    if(guide_content STREQUAL guide_original)
        message(FATAL_ERROR "Failed to patch Inlong-only guide JS: ${guide_js}")
    endif()

    file(WRITE "${guide_js}" "${guide_content}")
endfunction()

# Assemble the entire package on the same volume before touching a working install.
if(NOT SLIC3R_APP_KEY MATCHES "^[A-Za-z][A-Za-z0-9_-]*$" OR
   NOT EXISTS "${BUILD_ROOT}/CMakeCache.txt" OR BUILD_ROOT STREQUAL SOURCE_ROOT)
    message(FATAL_ERROR "Invalid install_only_inlong build root")
endif()
file(LOCK "${BUILD_ROOT}/CMakeFiles/install_only_inlong.lock" GUARD PROCESS TIMEOUT 0)
set(destination "${OUTPUT_DIR}")
foreach(path "${destination}" "${destination}/data_dir")
    if(IS_SYMLINK "${path}" OR (EXISTS "${path}" AND NOT IS_DIRECTORY "${path}"))
        message(FATAL_ERROR "Refusing to replace a linked or non-directory path: ${path}")
    endif()
    if(EXISTS "${path}")
        get_filename_component(actual "${path}" REALPATH)
        string(TOLOWER "${actual}" actual)
        string(TOLOWER "${path}" expected)
        if(NOT actual STREQUAL expected)
            message(FATAL_ERROR "Refusing to replace a redirected directory: ${path}")
        endif()
    endif()
endforeach()

# Detect missing inputs before creating a staging directory.
set(required_profiles InlongFilamentLibrary INLONG _Infinity3DP
    InlongFilamentLibrary.json INLONG.json _Infinity3DP.json blacklist.json hotend.stl)
foreach(item IN LISTS required_profiles)
    if(NOT EXISTS "${profiles_dir}/${item}")
        message(FATAL_ERROR "Missing required profile item: ${item}")
    endif()
endforeach()
foreach(item inlong-slicer.exe "${SLIC3R_APP_KEY}.dll" python/python.exe)
    if(NOT EXISTS "${binary_dir}/${item}")
        message(FATAL_ERROR "Missing required runtime file: ${item}")
    endif()
endforeach()

string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef package_id)
set(transaction "${BUILD_ROOT}/.inlong-${package_id}")
if(EXISTS "${transaction}" OR IS_SYMLINK "${transaction}")
    message(FATAL_ERROR "Package staging directory already exists")
endif()
set(OUTPUT_DIR "${transaction}/next")
set(previous "${transaction}/previous")
file(MAKE_DIRECTORY "${OUTPUT_DIR}")

file(GLOB runtime_files
    "${binary_dir}/*.dll"
    "${binary_dir}/*.exe"
)
foreach(runtime_file IN LISTS runtime_files)
    file(COPY "${runtime_file}" DESTINATION "${OUTPUT_DIR}")
endforeach()

set(python_runtime_dir "${binary_dir}/python")
file(COPY "${python_runtime_dir}" DESTINATION "${OUTPUT_DIR}")

if(DEFINED SYSTEM_RUNTIME_LIBS AND NOT "${SYSTEM_RUNTIME_LIBS}" STREQUAL "")
    string(REPLACE "|" ";" system_runtime_libs "${SYSTEM_RUNTIME_LIBS}")
    foreach(system_runtime IN LISTS system_runtime_libs)
        if(EXISTS "${system_runtime}")
            file(COPY "${system_runtime}" DESTINATION "${OUTPUT_DIR}")
        endif()
    endforeach()
endif()

if(EXISTS "${SOURCE_ROOT}/LICENSE.txt")
    file(COPY "${SOURCE_ROOT}/LICENSE.txt" DESTINATION "${OUTPUT_DIR}")
endif()

file(MAKE_DIRECTORY "${OUTPUT_DIR}/resources")
file(GLOB resource_entries RELATIVE "${resources_dir}" "${resources_dir}/*")
foreach(resource_entry IN LISTS resource_entries)
    if(NOT resource_entry STREQUAL "profiles")
        file(COPY "${resources_dir}/${resource_entry}" DESTINATION "${OUTPUT_DIR}/resources")
    endif()
endforeach()

# Both printer-selection pages load this shared model-list implementation.
inlong_only_patch_guide_js("${OUTPUT_DIR}/resources/web/guide/21/common.js")

set(output_profiles_dir "${OUTPUT_DIR}/resources/profiles")
file(MAKE_DIRECTORY "${output_profiles_dir}")

set(profile_dirs
    "InlongFilamentLibrary"
    "INLONG"
    "_Infinity3DP"
    "user"
)
foreach(profile_dir IN LISTS profile_dirs)
    if(IS_DIRECTORY "${profiles_dir}/${profile_dir}")
        file(COPY "${profiles_dir}/${profile_dir}" DESTINATION "${output_profiles_dir}")
    endif()
endforeach()

set(profile_files
    "InlongFilamentLibrary.json"
    "INLONG.json"
    "_Infinity3DP.json"
    "blacklist.json"
    "hotend.stl"
)
foreach(profile_file IN LISTS profile_files)
    if(EXISTS "${profiles_dir}/${profile_file}")
        file(COPY "${profiles_dir}/${profile_file}" DESTINATION "${output_profiles_dir}")
    endif()
endforeach()

foreach(required_profile IN LISTS required_profiles)
    if(NOT EXISTS "${output_profiles_dir}/${required_profile}")
        message(FATAL_ERROR "install_only_inlong did not copy required profile item: ${required_profile}")
    endif()
endforeach()

if(NOT EXISTS "${OUTPUT_DIR}/python/python.exe")
    message(FATAL_ERROR "install_only_inlong did not copy the bundled Python runtime")
endif()

if(NOT EXISTS "${OUTPUT_DIR}/inlong-slicer.exe" OR NOT EXISTS "${OUTPUT_DIR}/${SLIC3R_APP_KEY}.dll")
    message(FATAL_ERROR "Missing InlongSlicer launcher or library")
endif()

file(GLOB copied_profile_entries RELATIVE "${output_profiles_dir}" "${output_profiles_dir}/*")
list(LENGTH copied_profile_entries copied_profile_count)
# Use cmake -E for a recoverable rename on the minimum supported CMake version.
# Never copy portable settings into another package, and never delete them.
if(NOT EXISTS "${destination}/data_dir")
    file(MAKE_DIRECTORY "${OUTPUT_DIR}/data_dir")
endif()
if(EXISTS "${destination}")
    file(RENAME "${destination}" "${previous}")
endif()
if(EXISTS "${previous}/data_dir")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E rename "${previous}/data_dir" "${OUTPUT_DIR}/data_dir"
                    RESULT_VARIABLE moved)
    if(NOT moved STREQUAL "0")
        file(RENAME "${previous}" "${destination}")
        message(FATAL_ERROR "Cannot transfer portable settings. The previous installation was restored.")
    endif()
endif()

execute_process(COMMAND "${CMAKE_COMMAND}" -E rename "${OUTPUT_DIR}" "${destination}"
                RESULT_VARIABLE installed)
if(NOT installed STREQUAL "0")
    if(EXISTS "${previous}")
        if(DEFINED moved)
            file(RENAME "${OUTPUT_DIR}/data_dir" "${previous}/data_dir")
        endif()
        file(RENAME "${previous}" "${destination}")
    endif()
    message(FATAL_ERROR "Cannot publish the staged Inlong-only runtime")
endif()
if(EXISTS "${previous}/data_dir" OR IS_SYMLINK "${previous}/data_dir")
    message(FATAL_ERROR "Unexpected settings left in ${previous}. The previous installation has been retained.")
endif()
file(REMOVE_RECURSE "${transaction}")
message(STATUS "Installed Inlong-only runtime to ${destination}")
message(STATUS "Copied ${copied_profile_count} profile root entries")
