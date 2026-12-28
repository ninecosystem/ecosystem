set({{prefix}}_TEMPLATE_PATHS
{{paths}})
# A changed membership selects a fresh include root on reconfiguration.
string(SHA256 _ecosystem_template_set "${{{prefix}}_TEMPLATE_PATHS}")
set({{prefix}}_TEMPLATE_INCLUDE "${CMAKE_CURRENT_BINARY_DIR}/ecosystem-templates/{{prefix}}/${_ecosystem_template_set}")
foreach(_ecosystem_tpp IN LISTS {{prefix}}_TEMPLATE_PATHS)
    set(_ecosystem_forwarder "${{{prefix}}_TEMPLATE_INCLUDE}/${_ecosystem_tpp}")
    get_filename_component(_ecosystem_directory "${_ecosystem_forwarder}" DIRECTORY)
    file(RELATIVE_PATH _ecosystem_definition "${_ecosystem_directory}" "{{src}}/${_ecosystem_tpp}")
    # Keep one authored file identity for compiler dependencies and Clang observations.
    # A quoted include cannot spell every legal filesystem path.
    if(_ecosystem_definition MATCHES "[\"\r\n]")
        configure_file("{{src}}/${_ecosystem_tpp}" "${_ecosystem_forwarder}" COPYONLY)
    else()
        file(CONFIGURE OUTPUT "${_ecosystem_forwarder}" CONTENT [[#include "@_ecosystem_definition@"
]] @ONLY)
    endif()
endforeach()
