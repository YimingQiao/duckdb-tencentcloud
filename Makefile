PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
EXT_NAME := tencentcloud
EXT_CONFIG := $(PROJ_DIR)extension_config.cmake
# The pinned DuckDB 2.x release requires an explicit version for its binary ABI footer.
OVERRIDE_GIT_DESCRIBE ?= v2.0.1
DEFAULT_TEST_EXTENSION_DEPS := httpfs
T ?= "test/sql/*"

include extension-ci-tools/makefiles/duckdb_extension.Makefile
