option(ECOSYSTEM_BUILD_TESTS "Build declared test components" OFF)
option(ECOSYSTEM_BUILD_BENCHMARKS "Build declared benchmark components" OFF)
option(ECOSYSTEM_ENABLE_COVERAGE "Enable LLVM coverage instrumentation" OFF)
option(ECOSYSTEM_PROFILE_KDE "Enable KDE-linked artifacts declared by the manifest" OFF)
option(ECOSYSTEM_PROFILE_ANDROID "Enable Android-oriented facade settings declared by the manifest" OFF)

if (NOT DEFINED ECOSYSTEM_PROJECT_ROOT)
    get_filename_component(ECOSYSTEM_PROJECT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
endif ()

# Actors already allocate a separate build tree for each native profile.
# Keep the selected configuration's products at its root for run and checks.
get_property(_ecosystem_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if (_ecosystem_multi_config AND NOT ECOSYSTEM_PROFILE_ANDROID AND CMAKE_BUILD_TYPE MATCHES "^(Debug|Release)$")
    string(TOUPPER "${CMAKE_BUILD_TYPE}" _ecosystem_profile)
    foreach (_kind IN ITEMS RUNTIME LIBRARY ARCHIVE)
        set(CMAKE_${_kind}_OUTPUT_DIRECTORY_${_ecosystem_profile} "${CMAKE_CURRENT_BINARY_DIR}")
    endforeach ()
endif ()

