add_library(iceberg_catalog_metastore_nessie OBJECT iceberg_nessie_metastore.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:iceberg_catalog_metastore_nessie>
    PARENT_SCOPE)
