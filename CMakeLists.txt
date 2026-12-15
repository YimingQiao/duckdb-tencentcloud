cmake_minimum_required(VERSION 3.15)
project(tencentcloud LANGUAGES CXX)

include_directories(src/include)
set(EXTENSION_SOURCES
    src/tencentcloud_extension.cpp
    src/tencentcloud_secret.cpp)
if(NOT EMSCRIPTEN)
    find_package(CURL 7.68 REQUIRED)
    find_package(OpenSSL REQUIRED)
    find_package(LibXml2 REQUIRED)
    list(APPEND EXTENSION_SOURCES
        src/tencentcloud_credentials.cpp
        src/tencentcloud_api.cpp src/tencentcloud_sts.cpp
        src/tencentcloud_identity.cpp
        src/tencentcloud_discovery.cpp
        src/cos_buckets.cpp)
endif()
add_library(tencentcloud_extension STATIC ${EXTENSION_SOURCES})
build_loadable_extension(tencentcloud "" ${EXTENSION_SOURCES})
if(NOT EMSCRIPTEN)
    foreach(target IN ITEMS tencentcloud_extension tencentcloud_loadable_extension)
        if(DUCKDB_MAJOR_VERSION GREATER_EQUAL 2)
            target_compile_definitions(${target} PRIVATE TENCENTCLOUD_TYPED_KWARGS)
            # 2.0.0 lacks HTTPParams::RequireServerCertificateVerification. Use verified libcurl there.
            if(NOT "${DUCKDB_MAJOR_VERSION}.${DUCKDB_MINOR_VERSION}.${DUCKDB_PATCH_VERSION}" VERSION_EQUAL "2.0.0")
                target_compile_definitions(${target} PRIVATE TENCENTCLOUD_HTTP_TRANSPORT)
            endif()
        endif()
        target_link_libraries(${target} LibXml2::LibXml2 duckdb_yyjson CURL::libcurl OpenSSL::Crypto)
    endforeach()
endif()

install(TARGETS tencentcloud_extension EXPORT "${DUCKDB_EXPORT_SET}"
        ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

if(NOT EMSCRIPTEN)
    add_executable(tencentcloud_metadata_test EXCLUDE_FROM_ALL
                   test/cpp/test_instance_role.cpp test/cpp/test_sts.cpp
                   src/tencentcloud_credentials.cpp src/tencentcloud_api.cpp src/tencentcloud_sts.cpp)
    target_link_libraries(tencentcloud_metadata_test duckdb duckdb_yyjson CURL::libcurl OpenSSL::Crypto)
endif()
