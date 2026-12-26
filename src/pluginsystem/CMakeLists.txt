cmake_minimum_required( VERSION 3.16 )
# Dual pluginsystem: plain (server) + _cl (client inject). Both TUs reach the
# dual-ABI convar.h and modsystem.cpp reaches ivscript.h.
macro( add_pluginsystem_lib LIB_NAME )
add_module( "lib" ${LIB_NAME} "vpc" ${FOLDER_CONTEXT} TRUE TRUE )

start_sources()

add_sources( SOURCE_GROUP "Private"
    "modsystem.cpp"
    "modsystem.h"
    "pluginsystem.cpp"
    "pluginsystem.h"
    "pluginhost.cpp"
    "pluginhost.h"
    "plugin_verify.cpp"
    "plugin_verify.h"
    "plugin_keys.h"
    "plugin_wasm.cpp"
    "plugin_wasm.h"
    "plugin_native.cpp"
    "plugin_native.h"
    "plugin_storage.cpp"
    "mod_script_api.cpp"
    "mod_script_api.h"
    "chat_ui_api.cpp"
    "chat_ui_api.h"
    "engine_mod_manifest.cpp"
    "engine_mod_manifest.h"
    "engine_mod_hooks.cpp"
    "engine_mod_hooks.h"
    "engine_mod_api.cpp"
    "engine_mod_instance.h"
    "engine_mod_host.cpp"
    "engine_mod_host.h"
)

add_sources( SOURCE_GROUP "Public"
    "ipluginsystem.h"
)

end_sources()

target_link_libraries( ${PROJECT_NAME} PUBLIC wamr libcurl crypt32 bcrypt psapi )

if( ${LIB_NAME} STREQUAL "pluginsystem_cl" )
target_compile_definitions( ${PROJECT_NAME} PRIVATE
    "CLIENT_DLL"

)
endif()
endmacro()

add_pluginsystem_lib( "pluginsystem" )
add_pluginsystem_lib( "pluginsystem_cl" )
