cmake_minimum_required(VERSION 3.20)
project(ecosystem VERSION 0.1.0 LANGUAGES C CXX)

find_package(nlohmann_json 3.12 CONFIG REQUIRED)
file(GLOB_RECURSE sources CONFIGURE_DEPENDS google/src/*.cpp)
add_library(ecosystem_core STATIC ${sources})
target_compile_features(ecosystem_core PUBLIC cxx_std_20)
target_include_directories(ecosystem_core PUBLIC google/include)
target_link_libraries(ecosystem_core PUBLIC nlohmann_json::nlohmann_json)
set_property(SOURCE google/src/workspace/template_text.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    "ECOSYSTEM_BUILD_ROOT=\"${CMAKE_CURRENT_BINARY_DIR}\""
    "ECOSYSTEM_SOURCE_TEMPLATE_ROOT=\"${CMAKE_CURRENT_SOURCE_DIR}/assets/templates\""
    "ECOSYSTEM_INSTALL_TEMPLATE_PATH=\"../share/ecosystem/templates\"")

find_package(LLVM CONFIG REQUIRED)
find_package(Clang CONFIG REQUIRED)
target_include_directories(ecosystem_core SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
target_link_libraries(ecosystem_core PUBLIC libclang)
