cmake_minimum_required(VERSION 3.15)
project(tencentcloud LANGUAGES CXX)

find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)
include_directories(src/include)
set(EXTENSION_SOURCES
    src/tencentcloud_extension.cpp
    src/tencentcloud_secret.cpp
    src/tencentcloud_credentials.cpp
    src/tencentcloud_sts.cpp)
add_library(tencentcloud_extension STATIC ${EXTENSION_SOURCES})
build_loadable_extension(tencentcloud "" ${EXTENSION_SOURCES})
foreach(target IN ITEMS tencentcloud_extension tencentcloud_loadable_extension)
    target_link_libraries(${target} duckdb_yyjson CURL::libcurl OpenSSL::Crypto)
endforeach()

install(TARGETS tencentcloud_extension EXPORT "${DUCKDB_EXPORT_SET}"
        ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

add_executable(tencentcloud_metadata_test EXCLUDE_FROM_ALL
               test/cpp/test_instance_role.cpp test/cpp/test_sts.cpp
               src/tencentcloud_credentials.cpp src/tencentcloud_sts.cpp)
target_link_libraries(tencentcloud_metadata_test duckdb duckdb_yyjson CURL::libcurl OpenSSL::Crypto)
