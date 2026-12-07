cmake_minimum_required(VERSION 3.19)

# write_plugin_json(INPUT <merged.json> PLUGIN <name> OUTPUT <file>
#                   [SCRIPT <split_plugin_json.py>])
function(mv_get_plugin_info)
    cmake_parse_arguments(ARG "" "INPUT;PLUGIN_NAME;OUTPUT;SCRIPT" "" ${ARGN})

    if(NOT ARG_INPUT OR NOT ARG_PLUGIN_NAME OR NOT ARG_OUTPUT)
        message(FATAL_ERROR "mv_get_plugin_info: INPUT, PLUGIN_NAME and OUTPUT are required")
    endif()
    if(NOT ARG_SCRIPT)
        set(ARG_SCRIPT "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/get_plugin_info.py")
    endif()
    if(NOT Python_EXECUTABLE)
        find_package(Python REQUIRED COMPONENTS Interpreter)
    endif()

    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${ARG_INPUT}" "${ARG_SCRIPT}")

    execute_process(
        COMMAND "${Python_EXECUTABLE}" "${ARG_SCRIPT}"
                --input "${ARG_INPUT}"
                --plugin "${ARG_PLUGIN_NAME}"
                --output "${ARG_OUTPUT}"
        RESULT_VARIABLE res
        ERROR_VARIABLE err
    )
    if(NOT res EQUAL 0)
        message(FATAL_ERROR "mv_get_plugin_info failed for '${ARG_PLUGIN_NAME}':\n${err}")
    endif()
endfunction()