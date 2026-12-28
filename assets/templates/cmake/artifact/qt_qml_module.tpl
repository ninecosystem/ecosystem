if (ANDROID)
    # Check the host QML tools selected by Qt before compiling their generated C++.
    find_package(Qt6QmlTools CONFIG REQUIRED PATHS "${Qt6QmlTools_DIR}" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    if (NOT Qt6QmlTools_VERSION VERSION_EQUAL Qt6_VERSION)
        message(FATAL_ERROR "Android QML target Qt ${Qt6_VERSION} requires matching host QML tools. Found ${Qt6QmlTools_VERSION} at ${Qt6QmlTools_DIR}. Set QT_HOST_PATH to a matching host kit and configure in a fresh Android build directory.")
    endif ()
endif ()
if (COMMAND qt_policy)
    if (Qt6_VERSION VERSION_GREATER_EQUAL 6.5)
        qt_policy(SET QTP0001 NEW)
    endif ()
    if (Qt6_VERSION VERSION_GREATER_EQUAL 6.8)
        qt_policy(SET QTP0004 NEW)
    endif ()
endif ()
{{resource_alias_block}}
qt_add_qml_module({{target_name}}
    URI {{qml_uri}}
    VERSION {{qml_version}}
    RESOURCE_PREFIX /qt/qml
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml/{{target_name}}/{{qml_uri_path}}"
    QML_FILES
{{qml_files_block}})
