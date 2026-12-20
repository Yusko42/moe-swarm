if(NOT DEFINED UI_DIST OR NOT DEFINED UI_DEST)
    message(FATAL_ERROR "copy_ui.cmake requires UI_DIST and UI_DEST")
endif()

if(NOT EXISTS "${UI_DIST}/index.html")
    if(REQUIRE_UI)
        message(FATAL_ERROR
            "Web UI is missing at ${UI_DIST}. Run npm ci and npm run build in ui/.")
    endif()
    return()
endif()

if(IS_DIRECTORY "${UI_DIST}/index.html")
    message(FATAL_ERROR "Web UI index.html is not a regular file: ${UI_DIST}/index.html")
endif()

if(EXISTS "${UI_DEST}")
    get_filename_component(_ui_dist_real "${UI_DIST}" REALPATH)
    get_filename_component(_ui_dest_real "${UI_DEST}" REALPATH)
    if(_ui_dist_real STREQUAL _ui_dest_real)
        return()
    endif()
endif()

file(GLOB_RECURSE UI_SOURCE_FILES
    LIST_DIRECTORIES FALSE
    RELATIVE "${UI_DIST}"
    "${UI_DIST}/*"
)

# Validate all destinations before mutating anything so a malformed build
# cannot leave the previously packaged UI half-updated.
foreach(relative_path IN LISTS UI_SOURCE_FILES)
    if(IS_DIRECTORY "${UI_DEST}/${relative_path}")
        message(FATAL_ERROR
            "Destination path is a directory, expected a file: ${UI_DEST}/${relative_path}")
    endif()
endforeach()

file(MAKE_DIRECTORY "${UI_DEST}")

foreach(relative_path IN LISTS UI_SOURCE_FILES)
    if(relative_path STREQUAL "index.html")
        continue()
    endif()
    get_filename_component(parent_dir "${UI_DEST}/${relative_path}" DIRECTORY)
    file(MAKE_DIRECTORY "${parent_dir}")
    file(COPY_FILE
        "${UI_DIST}/${relative_path}"
        "${UI_DEST}/${relative_path}"
        ONLY_IF_DIFFERENT
    )
endforeach()

# Publish index.html last so it never references assets that are not copied yet.
file(COPY_FILE
    "${UI_DIST}/index.html"
    "${UI_DEST}/index.html"
    ONLY_IF_DIFFERENT
)

if(EXISTS "${UI_DEST}")
    file(GLOB_RECURSE UI_DEST_FILES
        LIST_DIRECTORIES FALSE
        RELATIVE "${UI_DEST}"
        "${UI_DEST}/*"
    )
    foreach(relative_path IN LISTS UI_DEST_FILES)
        list(FIND UI_SOURCE_FILES "${relative_path}" source_index)
        if(source_index EQUAL -1)
            file(REMOVE "${UI_DEST}/${relative_path}")
        endif()
    endforeach()

    file(GLOB_RECURSE UI_DEST_DIRS
        LIST_DIRECTORIES TRUE
        RELATIVE "${UI_DEST}"
        "${UI_DEST}/*"
    )
    set(remaining_dirs "${UI_DEST_DIRS}")
    while(remaining_dirs)
        set(next_dirs "")
        foreach(relative_dir IN LISTS remaining_dirs)
            if(IS_DIRECTORY "${UI_DEST}/${relative_dir}")
                file(GLOB children "${UI_DEST}/${relative_dir}/*")
                if(children)
                    list(APPEND next_dirs "${relative_dir}")
                else()
                    file(REMOVE_RECURSE "${UI_DEST}/${relative_dir}")
                endif()
            endif()
        endforeach()
        if(next_dirs STREQUAL remaining_dirs)
            break()
        endif()
        set(remaining_dirs "${next_dirs}")
    endwhile()
endif()
