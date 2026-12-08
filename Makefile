PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
EXT_NAME := tencentcloud
EXT_CONFIG := $(PROJ_DIR)extension_config.cmake
# Match the ABI footer to the selected DuckDB release (including LTS).
OVERRIDE_GIT_DESCRIBE ?= $(or $(filter v%,$(DUCKDB_VERSION)),$(shell git -C "$(PROJ_DIR)duckdb" describe --tags --exact-match HEAD 2>/dev/null))
# Browser tests load the httpfs package shipped for the DuckDB-Wasm host.
ifeq ($(filter wasm_%,$(MAKECMDGOALS) $(DUCKDB_PLATFORM)),)
DEFAULT_TEST_EXTENSION_DEPS := httpfs
endif
T ?= "test/sql/*"

include extension-ci-tools/makefiles/duckdb_extension.Makefile
