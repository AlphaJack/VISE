add_library(hello_asi SHARED src/main.cpp)
target_link_libraries(hello_asi PRIVATE vise::sdk)

set_target_properties(hello_asi PROPERTIES
    PREFIX ""
    OUTPUT_NAME "hello"
    SUFFIX ".asi"
)
if(WIN32)
    vise_attach_win32_version(hello_asi DESCRIPTION "VISE sample native plugin")
endif()

if(MSVC)
    set_property(TARGET hello_asi PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_compile_options(hello_asi PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(hello_asi PRIVATE -Wall -Wextra -Wpedantic)
endif()
