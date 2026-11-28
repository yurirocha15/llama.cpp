include_directories(${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR})

# server-context containing the core server logic, used by llama-server and CLI

set(TARGET server-context)

add_library(${TARGET} STATIC
    server-chat.cpp
    server-chat.h
    server-task.cpp
    server-task.h
    server-queue.cpp
    server-queue.h
    server-common.cpp
    server-common.h
    server-decision.cpp
    server-decision.h
    server-context.cpp
    server-context.h
    server-realtime.cpp
    server-realtime.h
    server-stream.cpp
    server-stream.h
    server-tools.cpp
    server-tools.h
    server-mcp.cpp
    server-mcp.h
    server-schema.cpp
    server-schema.h
    server-slot-sched.cpp
    server-slot-sched.h
)

if (BUILD_SHARED_LIBS)
    set_target_properties(${TARGET} PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

target_include_directories(${TARGET} PRIVATE ../mtmd)
target_include_directories(${TARGET} PRIVATE ${PROJECT_SOURCE_DIR})
target_link_libraries(${TARGET} PUBLIC llama-common mtmd ${CMAKE_THREAD_LIBS_INIT})
target_link_libraries(${TARGET} PRIVATE vendor::hash)

# the MCP client on mcp-cpp-sdk (https://github.com/yurirocha15/mcp-cpp-sdk), in place of server-mcp.cpp

option(LLAMA_SERVER_MCP_SDK "llama-server: build the MCP client on mcp-cpp-sdk, which needs Boost and OpenSSL 3" ON)
set(LLAMA_SERVER_MCP_SDK_GIT_TAG "v0.4.0" CACHE STRING "llama-server: the mcp-cpp-sdk tag or commit to build")

if (LLAMA_SERVER_MCP_SDK)
    if (CMAKE_VERSION VERSION_LESS 3.24)
        message(FATAL_ERROR "LLAMA_SERVER_MCP_SDK needs CMake 3.24 or newer; -DLLAMA_SERVER_MCP_SDK=OFF builds the bundled MCP client")
    endif()

    # mcp-cpp-sdk finds nlohmann_json with find_package: point it to vendor/, so the server holds one copy
    file(STRINGS ${PROJECT_SOURCE_DIR}/vendor/nlohmann/json.hpp _nlohmann_defines
         REGEX "^#define NLOHMANN_JSON_VERSION_(MAJOR|MINOR|PATCH) ")
    set(_nlohmann_version "")
    foreach (_part MAJOR MINOR PATCH)
        string(REGEX MATCH "NLOHMANN_JSON_VERSION_${_part} ([0-9]+)" _match "${_nlohmann_defines}")
        list(APPEND _nlohmann_version ${CMAKE_MATCH_1})
    endforeach()
    list(JOIN _nlohmann_version "." _nlohmann_version)
    set(_nlohmann_include_dir ${PROJECT_SOURCE_DIR}/vendor)
    file(CONFIGURE OUTPUT ${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/nlohmann_json-config.cmake @ONLY CONTENT [=[
if (NOT TARGET nlohmann_json::nlohmann_json)
    add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED GLOBAL)
    set_target_properties(nlohmann_json::nlohmann_json PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "@_nlohmann_include_dir@")
endif()
]=])
    file(CONFIGURE OUTPUT ${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/nlohmann_json-config-version.cmake @ONLY CONTENT [=[
set(PACKAGE_VERSION "@_nlohmann_version@")
set(PACKAGE_VERSION_COMPATIBLE FALSE)
if (PACKAGE_FIND_VERSION_MAJOR EQUAL 3 AND NOT PACKAGE_FIND_VERSION VERSION_GREATER PACKAGE_VERSION)
    set(PACKAGE_VERSION_COMPATIBLE TRUE)
endif()
]=])

    # these stay in this directory: the static library only, and none of the SDK's tests
    set(MCP_CPP_SDK_BUILD_SHARED OFF)
    set(BUILD_TESTING OFF)

    include(FetchContent)
    FetchContent_Declare(mcp-cpp-sdk
        GIT_REPOSITORY https://github.com/yurirocha15/mcp-cpp-sdk.git
        GIT_TAG        ${LLAMA_SERVER_MCP_SDK_GIT_TAG}
        GIT_SHALLOW    TRUE)
    FetchContent_MakeAvailable(mcp-cpp-sdk)

    # the SDK needs C++20 and the rest of the server builds as C++17, so the client builds apart
    add_library(server-mcp-sdk OBJECT server-mcp-sdk.cpp server-mcp-sdk.h)
    target_include_directories(server-mcp-sdk PRIVATE ../mtmd ${PROJECT_SOURCE_DIR})
    target_link_libraries(server-mcp-sdk PRIVATE llama-common mcp::sdk_static)
    target_compile_definitions(server-mcp-sdk PUBLIC LLAMA_SERVER_MCP_SDK)
    if (BUILD_SHARED_LIBS)
        set_target_properties(server-mcp-sdk PROPERTIES POSITION_INDEPENDENT_CODE ON)
    endif()

    set_source_files_properties(server-mcp.cpp PROPERTIES HEADER_FILE_ONLY ON)
    target_sources(${TARGET} PRIVATE $<TARGET_OBJECTS:server-mcp-sdk>)
    target_link_libraries(${TARGET} PRIVATE $<LINK_ONLY:mcp::sdk_static>)
    target_compile_definitions(${TARGET} PUBLIC LLAMA_SERVER_MCP_SDK)
endif()

# llama-server-impl: server logic, reusable by app

set(TARGET llama-server-impl)

add_library(${TARGET}
    server.cpp
    server-connect.cpp
    server-connect.h
    server-http.cpp
    server-http.h
    server-models.cpp
    server-models.h
    server-models-sched.cpp
    server-models-sched.h
)
set_target_properties(${TARGET} PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)

target_include_directories(${TARGET} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(${TARGET} PRIVATE ../mtmd ${PROJECT_SOURCE_DIR})
target_link_libraries(${TARGET} PUBLIC server-context llama-ui cpp-httplib ${CMAKE_THREAD_LIBS_INIT})

add_dependencies(${TARGET} llama-ui-assets)

if(LLAMA_TOOLS_INSTALL)
    install(TARGETS ${TARGET} LIBRARY)
endif()

# llama-server executable

set(TARGET llama-server)

add_executable(${TARGET} main.cpp)
install(TARGETS ${TARGET} RUNTIME)

target_link_libraries(${TARGET} PRIVATE llama-server-impl)
target_compile_features(${TARGET} PRIVATE cxx_std_17)
