# Pointer-based catalogs

A metastore records the current metadata location for each table. The shared backend stages metadata files and publishes a pointer change. Its commit runner handles conflicts and uncertain outcomes. Put persistence-specific operations in the matching child.

- [sql/](sql/STRUCTURE.md) — DuckDB-backed SQL metastore and transactional pointer updates.
- [nessie/](nessie/STRUCTURE.md) — Nessie v2 API metastore, publishing a transaction as one Nessie commit.
