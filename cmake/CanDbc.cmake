FetchContent_Declare(dbcppp
    URL https://codeload.github.com/xR3b0rn/dbcppp/zip/refs/tags/v3.2.6
    URL_HASH SHA256=B6BE25C5B3505815757EF360E78F3FC28B80DB3B3FA6D01AEFF80184A4D89686
    SOURCE_SUBDIR unused)
FetchContent_MakeAvailable(dbcppp)

# Build the DBC library with its bundled Boost headers. The upstream v3.2.6
# build also requires the KCD/XML and CLI submodules, which AudioSim never uses.
set(dbc_build "${CMAKE_CURRENT_BINARY_DIR}/dbcppp")
file(GLOB dbc_headers "${dbcppp_SOURCE_DIR}/include/dbcppp/*.h")
foreach(header IN LISTS dbc_headers)
    get_filename_component(name "${header}" NAME)
    if(name STREQUAL "Export.h")
        file(CONFIGURE OUTPUT "${dbc_build}/include/dbcppp/${name}" CONTENT "#pragma once\n#define DBCPPP_API\n" @ONLY)
    else()
        configure_file("${header}" "${dbc_build}/include/dbcppp/${name}" COPYONLY)
    endif()
endforeach()

set(BYTE_ORDER Little)
if(CMAKE_CXX_BYTE_ORDER STREQUAL "BIG_ENDIAN")
    set(BYTE_ORDER Big)
endif()
configure_file("${dbcppp_SOURCE_DIR}/src/libdbcppp/EndianConfig.h.in"
               "${dbc_build}/src/libdbcppp/EndianConfig.h" @ONLY)
unset(BYTE_ORDER)

file(GLOB dbc_files "${dbcppp_SOURCE_DIR}/src/libdbcppp/*.cpp"
                    "${dbcppp_SOURCE_DIR}/src/libdbcppp/*.h"
                    "${dbcppp_SOURCE_DIR}/src/libdbcppp/*.inl")
set(dbc_sources "")
foreach(source IN LISTS dbc_files)
    get_filename_component(name "${source}" NAME)
    if(name MATCHES "^(CApi|KCD2Network|Network2C|Network2DBC|Network2Human)\\.cpp$")
        continue()
    endif()
    set(destination "${dbc_build}/src/libdbcppp/${name}")
    if(name STREQUAL "NetworkImpl.cpp")
        file(READ "${source}" content)
        string(REPLACE "else if (filename.extension() == \".kcd\")\n    {\n        result = LoadKCDFromIs(is);\n    }"
                       "" content "${content}")
        file(CONFIGURE OUTPUT "${destination}" CONTENT "${content}" @ONLY)
    else()
        configure_file("${source}" "${destination}" COPYONLY)
    endif()
    if(name MATCHES "\\.cpp$")
        list(APPEND dbc_sources "${destination}")
    endif()
endforeach()
add_library(AudioSimDbc STATIC ${dbc_sources})
set_target_properties(AudioSimDbc PROPERTIES CXX_STANDARD 17 POSITION_INDEPENDENT_CODE ON)
target_include_directories(AudioSimDbc PUBLIC "${dbc_build}/include"
    PRIVATE "${dbcppp_SOURCE_DIR}/third-party/boost")
if(MSVC)
    target_compile_options(AudioSimDbc PRIVATE /bigobj)
endif()
