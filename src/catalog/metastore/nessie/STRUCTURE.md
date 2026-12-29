# Nessie metastore

A Nessie catalog reached through the Nessie v2 API (`CATALOG_TYPE 'nessie'`). Nessie stores each table's current metadata location on a branch. DuckDB writes the metadata files itself, and a commit publishes all changes of a transaction in one Nessie commit on top of the branch hash the attempt read, so Nessie rejects it with a conflict if a key changed in between. This keeps the snapshot history that commits through Nessie's Iceberg REST endpoint drop.

[Implementation](iceberg_nessie_metastore.cpp)
