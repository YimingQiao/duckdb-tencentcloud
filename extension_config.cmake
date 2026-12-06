duckdb_extension_load(tencentcloud
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    EXTENSION_VERSION "${TENCENTCLOUD_RELEASE_VERSION}"
    LOAD_TESTS
)
if(COMMAND duckdb_extension_statically_link AND NOT BUILD_EXTENSIONS_ONLY)
    duckdb_extension_statically_link(tencentcloud)
    if("httpfs" IN_LIST CORE_EXTENSIONS)
        duckdb_extension_statically_link(httpfs)
    endif()
endif()
