# The portable directory belongs to the user once the application has run.
# Create it without resetting settings or copying them into another installation.
if(CMAKE_CONFIGURATION_TYPES)
    set(_inlong_binary_dir "${CMAKE_BINARY_DIR}/src/$<CONFIG>")
else()
    set(_inlong_binary_dir "${CMAKE_BINARY_DIR}/src")
endif()
add_custom_target(prepare_portable_data_dir ALL
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_inlong_binary_dir}/data_dir"
    VERBATIM
)
add_dependencies(InlongSlicer prepare_portable_data_dir)
install(DIRECTORY DESTINATION "data_dir")
