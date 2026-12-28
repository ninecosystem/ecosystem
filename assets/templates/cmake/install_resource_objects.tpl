install(TARGETS {{resource_targets}} EXPORT {{project_id}}Targets
        OBJECTS DESTINATION ${CMAKE_INSTALL_LIBDIR}/{{project_id}}
)
