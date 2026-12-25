cmake_minimum_required(VERSION 3.16)

project(llm-netbench VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Falls back to user-local install (~/.local) if PcapPlusPlus isn't found via
# CMAKE_PREFIX_PATH or system paths.
find_package(PcapPlusPlus REQUIRED CONFIG PATHS "$ENV{HOME}/.local")
find_package(CURL REQUIRED)
find_package(nlohmann_json 3.2.0 REQUIRED)

add_executable(${PROJECT_NAME}
    src/main.cpp
    src/llm_client.cpp
    src/wire_capture.cpp
)

target_include_directories(${PROJECT_NAME} PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(${PROJECT_NAME} PRIVATE
    PcapPlusPlus::Pcap++
    CURL::libcurl
    nlohmann_json::nlohmann_json
)
