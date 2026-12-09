# Unmodified core/ from TencentCloud/tencentcloud-sdk-cpp 3.3.227
# a3d8afa996ff59d02f8be28088860024814f0764. Only synchronous CommonClient is used.
project(tencentcloud_sdk_core VERSION 3.3.227 LANGUAGES CXX)
configure_file(core/src/Config.h.in include/tencentcloud/core/Config.h @ONLY)
file(GLOB_RECURSE sdk_sources CONFIGURE_DEPENDS core/src/*.cpp)
add_library(tencentcloud_sdk_core OBJECT ${sdk_sources})
set_target_properties(tencentcloud_sdk_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(tencentcloud_sdk_core PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/include core/include)
target_link_libraries(tencentcloud_sdk_core PRIVATE CURL::libcurl OpenSSL::Crypto)
