# The pinned dependency has no DLL annotations. MSVC needs both dllexport
# and dllimport for TimelineModel::staticMetaObject and the inline theme
# singleton must have one instance across the host and the QML module.
function(pluginbased_add_qtc_dll source_dir binary_dir)
    # moc and both libraries must see the same declarations. Leave the
    # FetchContent checkout (including a local source override) untouched.
    set(copy_dir "${CMAKE_CURRENT_BINARY_DIR}/qtc-msvc")
    file(COPY "${source_dir}/" DESTINATION "${copy_dir}"
        PATTERN ".git" EXCLUDE
        PATTERN "TimelineModel.h" EXCLUDE
        PATTERN "ComponentTheme.h" EXCLUDE)
    foreach(name IN ITEMS TimelineModel ComponentTheme)
        set(header "include/QtQuickComponents/${name}.h")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source_dir}/${header}")
        file(READ "${source_dir}/${header}" original)
        string(REPLACE "class ${name} : public " "class PLUGINBASED_QTC_API ${name} : public "
            patched "${original}")
        if(patched STREQUAL original)
            message(FATAL_ERROR "Expected QtQuickComponents declaration missing in ${header}")
        endif()
        file(CONFIGURE OUTPUT "${copy_dir}/${header}" CONTENT "${patched}" @ONLY)
    endforeach()

    add_subdirectory("${copy_dir}" "${binary_dir}")
    target_compile_definitions(QtQuickComponents
        PRIVATE PLUGINBASED_QTC_API=Q_DECL_EXPORT
        INTERFACE PLUGINBASED_QTC_API=Q_DECL_IMPORT)
endfunction()
