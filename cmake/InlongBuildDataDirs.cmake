# Only the standard Windows build outputs are disposable. Never reset an arbitrary
# --prefix, DESTDIR, CPack staging directory or an installed user's settings.
find_program(INLONG_BUILD_POWERSHELL NAMES pwsh powershell)
if(NOT INLONG_BUILD_POWERSHELL)
    message(FATAL_ERROR "PowerShell is required for portable Windows builds")
endif()
if(CMAKE_CONFIGURATION_TYPES)
    set(_inlong_layout Release)
else()
    set(_inlong_layout SingleConfig)
endif()
add_custom_target(prepare_portable_data_dir ALL
    COMMAND "${INLONG_BUILD_POWERSHELL}" -NoProfile -NonInteractive -File "${CMAKE_CURRENT_LIST_DIR}/ResetPortableDataDir.ps1"
            -BuildRoot "${CMAKE_BINARY_DIR}" -Layout "${_inlong_layout}" -Configuration "$<CONFIG>"
    VERBATIM
)
add_dependencies(InlongSlicer prepare_portable_data_dir)
string(CONFIGURE [=[
    if("$ENV{DESTDIR}" STREQUAL "" AND CMAKE_INSTALL_PREFIX STREQUAL "@CMAKE_BINARY_DIR@/@SLIC3R_APP_KEY@")
        execute_process(COMMAND "@INLONG_BUILD_POWERSHELL@" -NoProfile -NonInteractive
            -File "@CMAKE_CURRENT_LIST_DIR@/ResetPortableDataDir.ps1" -BuildRoot "@CMAKE_BINARY_DIR@" -Layout Install
            RESULT_VARIABLE reset_result)
        if(NOT reset_result STREQUAL "0")
            message(FATAL_ERROR "Cannot reset the portable install data directory")
        endif()
    endif()
]=] _inlong_reset_install @ONLY)
install(CODE "${_inlong_reset_install}")
install(DIRECTORY DESTINATION "data_dir")
