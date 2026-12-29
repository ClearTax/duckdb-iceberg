# The Nessie catalog (CATALOG_TYPE 'nessie') over the Nessie v2 API.
# test_nessie_mock_<config> runs against the Python mock (scripts/mock_nessie), which needs no Docker.
# test_nessie_v2_<config> runs against the Nessie server started with make nessie.
# Neither consults nor changes the active service catalog.
NESSIE_V2_TEST_CONFIG ?= release
NESSIE_V2_TEST_BINARY ?= $(PROJ_DIR)build/$(NESSIE_V2_TEST_CONFIG)/test/unittest
NESSIE_V2_TEST_FILTER ?= test/sql/local/catalog_test_config_setup/catalog_agnostic/*
NESSIE_V2_SPECIFIC_TESTS = test/sql/local/catalog_test_config_setup/catalog_specifc/nessie_v2/*

.PHONY: nessie-mock nessie-mock-stop test_nessie_mock test_nessie_v2
.PHONY: test_nessie_mock_release test_nessie_mock_debug test_nessie_mock_reldebug test_nessie_mock_relassert
.PHONY: test_nessie_v2_release test_nessie_v2_debug test_nessie_v2_reldebug test_nessie_v2_relassert

nessie-mock: nessie-mock-stop
	python3 -m scripts.mock_nessie.lifecycle start

nessie-mock-stop:
	python3 -m scripts.mock_nessie.lifecycle stop

test_nessie_mock_release test_nessie_mock_debug test_nessie_mock_reldebug test_nessie_mock_relassert:
	$(MAKE) test_nessie_mock NESSIE_V2_TEST_CONFIG="$(patsubst test_nessie_mock_%,%,$@)"

test_nessie_mock:
	@set -e; \
	if [ "$(SKIP_TESTS)" = "1" ]; then echo "Nessie mock catalog tests are skipped."; exit 0; fi; \
	trap '$(MAKE) nessie-mock-stop' EXIT; \
	$(MAKE) nessie-mock; \
	python3 -m unittest scripts.mock_nessie.test_model; \
	"$(NESSIE_V2_TEST_BINARY)" --test-config "$(PROJ_DIR)test/configs/nessie_mock.json" "$(NESSIE_V2_SPECIFIC_TESTS)"; \
	"$(NESSIE_V2_TEST_BINARY)" --test-config "$(PROJ_DIR)test/configs/nessie_mock.json" \
		'"$(NESSIE_V2_TEST_FILTER)"~"*.test_slow"'

test_nessie_v2_release test_nessie_v2_debug test_nessie_v2_reldebug test_nessie_v2_relassert:
	$(MAKE) test_nessie_v2 NESSIE_V2_TEST_CONFIG="$(patsubst test_nessie_v2_%,%,$@)"

test_nessie_v2:
	"$(NESSIE_V2_TEST_BINARY)" --test-config "$(PROJ_DIR)test/configs/nessie_v2.json" "$(NESSIE_V2_SPECIFIC_TESTS)" && \
	"$(NESSIE_V2_TEST_BINARY)" --test-config "$(PROJ_DIR)test/configs/nessie_v2.json" \
		'"$(NESSIE_V2_TEST_FILTER)"~"*.test_slow"'
