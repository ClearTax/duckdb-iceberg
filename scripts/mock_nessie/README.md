# Mock Nessie v2 API

A test-only Python standard-library server for the subset of the Nessie v2 API that the Nessie catalog
(`CATALOG_TYPE 'nessie'`, `src/catalog/metastore/nessie/`) uses. It keeps every commit in memory and applies
Nessie's commit rules: a conflict on the expected hash, content ids for updates and renames, namespaces that
must exist and be empty to be dropped, and paged, filtered entry listings (two entries per page).

It serves the same state on two ports:

- `http://127.0.0.1:19140`: open
- `http://127.0.0.1:19141`: requires `Authorization: Bearer mock-nessie-token`

The `main` and `dev` branches and the `release_tag` tag exist from the start. A table whose name contains
`__conflict_once`, `__reject` or `__fail_after_apply` makes a commit answer 409 once, 400, or 500 after applying.
Tests read what the server received with `read_json('http://127.0.0.1:19140/__mock/commits')` (one row per
operation) and `/__mock/requests`.

```sh
make nessie-mock                 # start; clears .catalogs/nessie_mock/warehouse
./build/release/test/unittest --test-config test/configs/nessie_mock.json \
  "test/sql/local/catalog_test_config_setup/catalog_specifc/nessie_v2/*"
make nessie-mock-stop

make test_nessie_mock_release    # start, run the model checks, the Nessie tests and the catalog-agnostic suite, stop
make test_nessie_v2_release      # the same SQL against the Nessie of make nessie (test/configs/nessie_v2.json)
python3 -m unittest scripts.mock_nessie.test_model
```

Run test files serially: they share one server.
