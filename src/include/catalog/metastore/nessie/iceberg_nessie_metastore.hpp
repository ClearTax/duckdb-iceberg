//===----------------------------------------------------------------------===//
//                         DuckDB
//
// catalog/metastore/nessie/iceberg_nessie_metastore.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/json_document.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/common/unordered_map.hpp"

#include "catalog/metastore/iceberg_metastore.hpp"
#include "catalog/rest/storage/iceberg_authorization.hpp"

namespace duckdb {

struct IcebergAttachInput;
struct HTTPResponse;

//! The Nessie content of a key, as the v2 API returns it
struct IcebergNessieContent {
	//! 'ICEBERG_TABLE', 'ICEBERG_VIEW' or 'NAMESPACE'
	string type;
	//! The content id, which a PUT that replaces the content must repeat
	string id;
	//! Of a table or view
	string metadata_location;
	//! Of a namespace
	case_insensitive_map_t<string> properties;
	//! The JSON object as returned, so a rename can re-PUT the content unchanged under the new key
	string json;
};

//! The fields Nessie records next to a table's metadata location, taken from the metadata file DuckDB wrote
struct IcebergNessieTableState {
	int64_t snapshot_id = -1;
	int32_t schema_id = 0;
	int32_t spec_id = 0;
	int32_t sort_order_id = 0;
};

//! An Iceberg catalog stored in Nessie, reached through the Nessie v2 API (not Nessie's Iceberg REST endpoint).
//!
//! Nessie only stores a pointer to each table's current metadata file: DuckDB writes the metadata files itself (see
//! IcebergClientCommit) and a commit asks Nessie to move the pointers, conditional on the branch hash the commit was
//! based on. This is how Trino's and Iceberg Java's Nessie catalogs commit. Nessie's Iceberg REST endpoint instead
//! writes metadata that only holds the current snapshot, which drops the table's history and leaves replaced files
//! out of reach of snapshot expiry, and it rejects table names with characters such as '::'.
//!
//! All changes of a DuckDB transaction are published in one Nessie commit, which Nessie applies atomically.
class IcebergNessieMetastore : public IcebergMetastore {
public:
	IcebergNessieMetastore(string api_uri, string branch, string warehouse,
	                       unique_ptr<IcebergAuthorization> authorization, string author);
	~IcebergNessieMetastore() override;

	//! Creates the backend of an ATTACH ... (TYPE ICEBERG, CATALOG_TYPE 'nessie')
	static unique_ptr<IcebergCatalogBackend> CreateBackend(IcebergAttachInput &input);
	//! The v2 API root for the 'uri' option: accepts the server ('http://host:19120'), its '/api' or '/api/v2' path,
	//! and the Iceberg REST endpoint ('.../iceberg[/<branch>]'), which shares the server
	static string ParseApiUri(const string &uri);

public:
	string Name() const override {
		return "Nessie Catalog";
	}
	bool AtomicCommits() const override {
		return true;
	}
	void GetCapabilities(IcebergBackendCapabilities &capabilities) const override;

	bool NamespaceExists(ClientContext &context, const IcebergNamespace &ns) override;
	vector<IcebergNamespace> ListNamespaces(ClientContext &context, const IcebergNamespace &parent) override;
	IcebergCatalogResult<case_insensitive_map_t<string>> LoadNamespaceProperties(ClientContext &context,
	                                                                             const IcebergNamespace &ns) override;
	case_insensitive_map_t<string> NewNamespaceProperties(const IcebergNamespace &ns) const override;
	vector<IcebergListedEntry> ListEntries(ClientContext &context, const IcebergNamespace &ns,
	                                       IcebergEntryKind kind) override;
	string LookupMetadataLocation(ClientContext &context, const IcebergEntryId &id, IcebergEntryKind kind) override;

	unique_ptr<IcebergMetastoreCommit> BeginCommit(ClientContext &context) override;
	string WriteMetadata(ClientContext &context, IcebergMetastoreCommit &commit, const IcebergEntryId &id,
	                     IcebergTableMetadata &metadata, optional_ptr<const IcebergTableMetadata> base,
	                     const string &base_location) override;

public:
	//===--------------------------------------------------------------------===//
	// v2 API
	//===--------------------------------------------------------------------===//
	//! The hash of the head of the branch
	string GetBranchHash(ClientContext &context);
	//! The content of 'key' on the branch, at 'hash' if it isn't empty. Returns false if there is none.
	bool GetContent(ClientContext &context, const vector<string> &key, const string &hash,
	                IcebergNessieContent &result);
	//! The keys of the entries with the content type 'content_type' directly below 'ns', at 'hash' if it isn't empty
	vector<vector<string>> ListKeys(ClientContext &context, const IcebergNamespace &ns, const string &content_type,
	                                const string &hash);
	//! Commits 'operations' (a JSON array) on top of 'expected_hash'. Throws a TransactionException on a conflict.
	void Commit(ClientContext &context, const string &expected_hash, const string &message, JSONWriter &writer,
	            JSONMutableValue operations);

	//! '<warehouse>/<namespace levels>', where tables of a namespace without a 'location' property are created
	string DefaultNamespaceLocation(const IcebergNamespace &ns) const;
	const string &GetAuthor() const {
		return author;
	}

	static vector<string> NamespaceKey(const IcebergNamespace &ns);
	static vector<string> EntryKey(const IcebergEntryId &id);
	static const char *ContentType(IcebergEntryKind kind);

private:
	unique_ptr<HTTPResponse> Request(ClientContext &context, RequestType type, const string &url,
	                                 const string &body = string());
	//! Parses the body of a response that must be a 200, throwing with the Nessie error message otherwise
	unique_ptr<JSONDocument> ParseResponse(HTTPResponse &response, const string &what);
	//! '<api>/trees/<branch>[@<hash>]'
	string TreeUrl(const string &hash) const;

private:
	//! '<server>/api/v2'
	const string api_uri;
	const string branch;
	const string warehouse;
	const string author;
	unique_ptr<IcebergAuthorization> authorization;
};

//! A commit attempt on a Nessie catalog. Every read of the attempt is pinned to the branch hash taken when it began,
//! the changes are buffered as Nessie operations, and Finish() publishes them in one commit on top of that hash: Nessie
//! rejects it with a conflict if another commit changed any of the keys since.
class IcebergNessieMetastoreCommit : public IcebergMetastoreCommit {
public:
	IcebergNessieMetastoreCommit(IcebergNessieMetastore &metastore, ClientContext &context, string base_hash);
	~IcebergNessieMetastoreCommit() override;

public:
	bool IsAtomic() const override {
		return true;
	}
	bool NamespaceExists(const IcebergNamespace &ns) override;
	void CreateNamespace(const IcebergNamespace &ns) override;
	void UpdateNamespaceProperties(const IcebergNamespacePropertyUpdate &update) override;
	void DropNamespace(const IcebergNamespace &ns) override;
	string LoadMetadataLocation(const IcebergEntryId &id, IcebergEntryKind kind) override;
	void CreateEntry(const IcebergEntryId &id, IcebergEntryKind kind, const string &metadata_location) override;
	void SwapMetadataLocation(const IcebergEntryId &id, IcebergEntryKind kind, const string &base_location,
	                          const string &new_location) override;
	void DropEntry(const IcebergEntryId &id, IcebergEntryKind kind) override;
	void RenameEntry(const IcebergEntryId &id, IcebergEntryKind kind, const string &new_name) override;
	void Finish() override;
	void Abort() override;

public:
	//! Records the fields of a metadata file DuckDB wrote, for the PUT that points a table at it
	void SetTableState(const string &metadata_location, IcebergNessieTableState state);

private:
	//! The content of 'key' at the base hash, as changed by this attempt so far. Returns false if there is none.
	bool Lookup(const vector<string> &key, IcebergNessieContent &result);
	//! The content of the entry 'id', throwing a CatalogException if it isn't one of 'kind'
	IcebergNessieContent LookupEntry(const IcebergEntryId &id, IcebergEntryKind kind);
	void AddPut(const vector<string> &key, JSONMutableValue content);
	void AddDelete(const vector<string> &key);
	JSONMutableValue TableContent(IcebergEntryKind kind, const string &content_id, const string &metadata_location);
	JSONMutableValue NamespaceContent(const IcebergNamespace &ns, const string &content_id,
	                                  const case_insensitive_map_t<string> &properties);

private:
	IcebergNessieMetastore &metastore;
	ClientContext &context;
	const string base_hash;
	JSONWriter writer;
	JSONMutableValue operations;
	idx_t operation_count = 0;
	//! The keys this attempt changed, mapped to their new content (absent from 'deleted')
	map<vector<string>, IcebergNessieContent> changed;
	set<vector<string>> deleted;
	unordered_map<string, IcebergNessieTableState> table_states;
	//! The entries this attempt changed, for the commit message
	vector<string> changed_names;
};

} // namespace duckdb
