set(ecosystem_library_assets)
foreach (category IN ITEMS{{categories}})
    _ecosystem_runtime_asset_files("{{source_root_expression}}/assets" category_files ${category})
    if (NOT category_files)
        message(FATAL_ERROR "{{target_name}} requires runtime files in assets/${category}")
    endif ()
    list(APPEND ecosystem_library_assets ${category_files})
endforeach ()
qt_add_resources({{target_name}} "{{project_id}}_{{target_name}}_assets"
        PREFIX "/{{project_id}}"
        BASE "{{source_root_expression}}/assets"
        FILES ${ecosystem_library_assets}
        OUTPUT_TARGETS {{target_name}}_asset_targets
)
