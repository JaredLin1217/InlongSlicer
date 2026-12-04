if (INLONG_TOOLS)
    set(_DEV_DEFS -DBOOST_ALL_NO_LIB -DBOOST_USE_WINAPI_VERSION=0x602 -DBOOST_SYSTEM_USE_UTF8)

    # generate_system_cache: pre-generates per-vendor <vendor>.opc files under resources/profiles for CI bundling.
    add_executable(generate_system_cache generate_system_cache.cpp)
    target_link_libraries(generate_system_cache libslic3r boost_headeronly)
    target_compile_definitions(generate_system_cache PRIVATE ${_DEV_DEFS})

endif()
