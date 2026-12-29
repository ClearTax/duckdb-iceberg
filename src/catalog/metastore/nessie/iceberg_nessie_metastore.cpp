#include "catalog/metastore/nessie/iceberg_nessie_metastore.hpp"

#include "duckdb/common/exception/http_exception.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unordered_set.hpp"

#include <algorithm>
#include "duckdb/main/attached_database.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"

#include "catalog/iceberg_attach.hpp"
#include "catalog/metastore/iceberg_metastore_backend.hpp"
#include "catalog/rest/api/api_utils.hpp"
#include "catalog/rest/storage/authorization/none.hpp"
#include "catalog/rest/storage/authorization/oauth2.hpp"
#include "core/metadata/iceberg_table_metadata.hpp"

namespace duckdb {

namespace {

constexpr const char *ICEBERG_TABLE = "ICEBERG_TABLE";
constexpr const char *ICEBERG_VIEW = "ICEBERG_VIEW";
constexpr const char *NAMESPACE = "NAMESPACE";
//! Nessie answers at most this many entries per page of a listing
constexpr const char *PAGE_SIZE = "250";

//! The ATTACH options that configure the authorization, as IcebergRestOptions passes them to the REST authorizations
const unordered_set<string> AUTHORIZATION_OPTIONS {
    "secret",         "token",         "refresh_token",     "expires_in",        "client_id",
    "client_secret",  "oauth2_scope",  "oauth2_server_uri", "oauth2_grant_type", "extra_http_headers",
    "authorization_type"};

//! A CEL string literal, as Nessie's entry filters take them
string CELString(const string &value) {
	string result = "'";
	for (auto c : value) {
		if (c == '\\' || c == '\'') {
			result += '\\';
		}
		result += c;
	}
	return result + "'";
}

JSONMutableValue KeyJSON(JSONWriter &writer, const vector<string> &key) {
	auto elements = writer.CreateArray();
	for (auto &element : key) {
		elements.AppendString(element);
	}
	auto result = writer.CreateObject();
	result.Add("elements", elements);
	return result;
}

vector<string> ParseKey(const JSONValue &key) {
	vector<string> result;
	auto elements = key.GetMember("elements");
	if (elements.IsValid() && elements.IsArray()) {
		elements.IterateArray([&](JSONValue element) { result.push_back(element.GetString()); });
	}
	return result;
}

string GetStringMember(const JSONValue &object, const string &name) {
	auto member = object.GetMember(name);
	if (!member.IsValid() || !member.IsString()) {
		return string();
	}
	return member.GetString();
}

IcebergNessieContent ParseContent(const JSONValue &content) {
	IcebergNessieContent result;
	result.type = GetStringMember(content, "type");
	result.id = GetStringMember(content, "id");
	result.metadata_location = GetStringMember(content, "metadataLocation");
	auto properties = content.GetMember("properties");
	if (properties.IsValid() && properties.IsObject()) {
		properties.IterateObject([&](const string &key, JSONValue value) {
			result.properties[key] = value.IsString() ? value.GetString() : value.ToString();
		});
	}
	result.json = content.ToString();
	return result;
}

string KeyToString(const vector<string> &key) {
	return StringUtil::Join(key, ".");
}

//! The 'message' of a Nessie error body ('{"status": ..., "reason": ..., "message": ...}'), or the body itself
string ErrorMessage(const string &body) {
	JSONParseError error;
	auto document = JSONDocument::TryParse(body.c_str(), body.size(), error);
	if (document && document->GetRoot().IsObject()) {
		auto message = GetStringMember(document->GetRoot(), "message");
		if (!message.empty()) {
			return message;
		}
	}
	return body;
}

} // namespace

//===--------------------------------------------------------------------===//
// Attach
//===--------------------------------------------------------------------===//

string IcebergNessieMetastore::ParseApiUri(const string &uri_p) {
	auto uri = uri_p;
	while (StringUtil::EndsWith(uri, "/")) {
		uri.pop_back();
	}
	// The Iceberg REST endpoint of the same server: '<server>/iceberg' or '<server>/iceberg/<branch>'
	auto iceberg = uri.rfind("/iceberg");
	if (iceberg != string::npos) {
		auto rest = uri.substr(iceberg + 8);
		if (rest.empty() || rest.find('/', 1) == string::npos) {
			uri = uri.substr(0, iceberg);
		}
	}
	if (StringUtil::EndsWith(uri, "/api/v2")) {
		return uri;
	}
	if (StringUtil::EndsWith(uri, "/api/v1")) {
		uri = uri.substr(0, uri.size() - 3);
	}
	if (StringUtil::EndsWith(uri, "/api")) {
		return uri + "/v2";
	}
	return uri + "/api/v2";
}

unique_ptr<IcebergCatalogBackend> IcebergNessieMetastore::CreateBackend(IcebergAttachInput &input) {
	string uri;
	string branch = "main";
	string author = "duckdb";
	// Whether the files of a commit that definitely failed are deleted: no branch references them
	bool remove_files_on_delete = true;
	IcebergRestOptions auth_options;
	for (auto &entry : input.client_options) {
		auto &option = entry.first;
		auto &value = entry.second;
		if (option == "type" || option == "read_only") {
			continue;
		}
		if (input.ParseGenericOption(option, value)) {
			continue;
		}
		if (option == "uri" || option == "endpoint") {
			uri = value.ToString();
		} else if (option == "branch" || option == "ref") {
			branch = value.ToString();
		} else if (option == "author") {
			author = value.ToString();
		} else if (option == "remove_files_on_delete") {
			remove_files_on_delete = value.DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();
		} else if (option == "purge_requested") {
			if (value.DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>()) {
				throw NotImplementedException("'purge_requested' is not supported for a Nessie catalog (CATALOG_TYPE "
				                              "'nessie'): DROP TABLE removes the table from the branch but keeps its "
				                              "files, which other branches and tags can reference");
			}
		} else if (AUTHORIZATION_OPTIONS.count(option)) {
			auth_options.options.emplace(option, value);
		} else {
			throw InvalidConfigurationException("Unsupported option '%s' for a Nessie catalog (CATALOG_TYPE 'nessie')",
			                                    option);
		}
	}
	input.VerifyDefaultSchemaPolicy();
	if (uri.empty()) {
		throw InvalidConfigurationException("Missing 'uri' option for a Nessie catalog: the Nessie server, e.g. "
		                                    "'http://localhost:19120'");
	}
	if (branch.empty()) {
		throw InvalidConfigurationException("'branch' cannot be empty");
	}
	if (branch.find('@') != string::npos) {
		throw InvalidConfigurationException("'branch' (%s) must name a branch: commits cannot be made on a hash",
		                                    branch);
	}

	auto api_uri = ParseApiUri(uri);
	auth_options.catalog_uri = api_uri;
	auth_options.name = input.name;
	auto type_entry = auth_options.options.find("authorization_type");
	auto authorization_type = IcebergAuthorizationType::INVALID;
	if (type_entry != auth_options.options.end()) {
		authorization_type = IcebergAuthorization::TypeFromString(StringUtil::Lower(type_entry->second.ToString()));
		auth_options.options.erase(type_entry);
	} else {
		// Credentials or a secret mean OAuth2, as they do for the REST catalog. Nessie servers often run without
		// authentication, so that is the default otherwise.
		bool has_credentials = false;
		for (auto &entry : auth_options.options) {
			if (entry.first != "extra_http_headers") {
				has_credentials = true;
			}
		}
		authorization_type = has_credentials ? IcebergAuthorizationType::OAUTH2 : IcebergAuthorizationType::NONE;
	}
	unique_ptr<IcebergAuthorization> authorization;
	switch (authorization_type) {
	case IcebergAuthorizationType::OAUTH2:
		authorization = OAuth2Authorization::FromAttachOptions(input.db, input.context, auth_options);
		break;
	case IcebergAuthorizationType::NONE:
		authorization = NoneAuthorization::FromAttachOptions(input.db, auth_options);
		break;
	default:
		throw InvalidConfigurationException("Unsupported 'authorization_type' for a Nessie catalog: only 'oauth2' "
		                                    "and 'none' are supported");
	}

	// Table locations are absolute paths, like those a catalog server assigns
	auto warehouse = input.info.path;
	if (!warehouse.empty()) {
		auto &fs = FileSystem::GetFileSystem(input.context);
		warehouse = fs.ExpandPath(warehouse);
		if (!FileSystem::IsRemoteFile(warehouse) && !fs.IsPathAbsolute(warehouse)) {
			warehouse = fs.JoinPath(FileSystem::GetWorkingDirectory(), warehouse);
		}
	}
	while (StringUtil::EndsWith(warehouse, "/")) {
		warehouse.pop_back();
	}
	auto metastore = make_uniq<IcebergNessieMetastore>(std::move(api_uri), std::move(branch), std::move(warehouse),
	                                                   std::move(authorization), author);
	// Fail on a wrong URI, branch or credentials at ATTACH rather than on the first query
	metastore->GetBranchHash(input.context);
	return make_uniq<IcebergMetastoreBackend>(std::move(metastore), remove_files_on_delete);
}

//===--------------------------------------------------------------------===//
// Metastore
//===--------------------------------------------------------------------===//

IcebergNessieMetastore::IcebergNessieMetastore(string api_uri_p, string branch_p, string warehouse_p,
                                               unique_ptr<IcebergAuthorization> authorization_p, string author_p)
    : api_uri(std::move(api_uri_p)), branch(std::move(branch_p)), warehouse(std::move(warehouse_p)),
      author(std::move(author_p)), authorization(std::move(authorization_p)) {
}

IcebergNessieMetastore::~IcebergNessieMetastore() {
}

void IcebergNessieMetastore::GetCapabilities(IcebergBackendCapabilities &capabilities) const {
	// Views are stored as ICEBERG_VIEW content, which this catalog doesn't handle yet
}

vector<string> IcebergNessieMetastore::NamespaceKey(const IcebergNamespace &ns) {
	return ns.levels;
}

vector<string> IcebergNessieMetastore::EntryKey(const IcebergEntryId &id) {
	auto key = id.ns.levels;
	key.push_back(id.name);
	return key;
}

const char *IcebergNessieMetastore::ContentType(IcebergEntryKind kind) {
	return kind == IcebergEntryKind::VIEW ? ICEBERG_VIEW : ICEBERG_TABLE;
}

string IcebergNessieMetastore::TreeUrl(const string &hash) const {
	auto ref = branch;
	if (!hash.empty()) {
		ref += "@" + hash;
	}
	return api_uri + "/trees/" + ref;
}

unique_ptr<HTTPResponse> IcebergNessieMetastore::Request(ClientContext &context, RequestType type, const string &url,
                                                         const string &body) {
	auto builder = IRCEndpointBuilder::FromURL(url);
	HTTPHeaders headers(*context.db);
	if (type == RequestType::POST_REQUEST) {
		headers.InsertIfAbsent("Content-Type", "application/json");
	}
	headers.InsertIfAbsent("Accept", "application/json");
	return authorization->Request(type, context, builder, headers, body);
}

unique_ptr<JSONDocument> IcebergNessieMetastore::ParseResponse(HTTPResponse &response, const string &what) {
	if (response.HasRequestError()) {
		throw IOException("Nessie request to %s failed: %s", what, response.GetRequestError().ToString());
	}
	if (response.status != HTTPStatusCode::OK_200) {
		throw HTTPException(response, "Nessie request to %s returned HTTP %d: %s", what,
		                    static_cast<int>(response.status), ErrorMessage(response.body));
	}
	JSONParseError error;
	auto document = JSONDocument::TryParse(response.body.c_str(), response.body.size(), error);
	if (!document || !document->GetRoot().IsObject()) {
		throw IOException("Nessie request to %s returned a body that is not a JSON object: %s", what, response.body);
	}
	return document;
}

string IcebergNessieMetastore::GetBranchHash(ClientContext &context) {
	auto url = TreeUrl(string());
	auto response = Request(context, RequestType::GET_REQUEST, url);
	if (!response->HasRequestError() && response->status == HTTPStatusCode::NotFound_404) {
		throw CatalogException("Nessie branch '%s' does not exist", branch);
	}
	auto document = ParseResponse(*response, "branch '" + branch + "'");
	auto reference = document->GetRoot().GetMember("reference");
	auto type = GetStringMember(reference, "type");
	if (!type.empty() && type != "BRANCH") {
		throw InvalidConfigurationException("Nessie reference '%s' is a %s, not a branch: commits need a branch",
		                                    branch, StringUtil::Lower(type));
	}
	auto hash = GetStringMember(reference, "hash");
	if (hash.empty()) {
		throw IOException("Nessie returned no hash for branch '%s'", branch);
	}
	return hash;
}

bool IcebergNessieMetastore::GetContent(ClientContext &context, const vector<string> &key, const string &hash,
                                        IcebergNessieContent &result) {
	// The POST form keeps the key out of the URL, so it can hold any character (e.g. '::' or '.')
	JSONWriter writer;
	auto keys = writer.CreateArray();
	keys.Append(KeyJSON(writer, key));
	auto body = writer.CreateObject();
	body.Add("requestedKeys", keys);
	writer.SetRoot(body);

	auto response = Request(context, RequestType::POST_REQUEST, TreeUrl(hash) + "/contents", writer.ToString());
	auto document = ParseResponse(*response, "the content of '" + KeyToString(key) + "'");
	bool found = false;
	auto contents = document->GetRoot().GetMember("contents");
	if (contents.IsValid() && contents.IsArray()) {
		contents.IterateArray([&](JSONValue entry) {
			if (found || ParseKey(entry.GetMember("key")) != key) {
				return;
			}
			auto content = entry.GetMember("content");
			if (content.IsValid() && content.IsObject()) {
				result = ParseContent(content);
				found = true;
			}
		});
	}
	return found;
}

vector<vector<string>> IcebergNessieMetastore::ListKeys(ClientContext &context, const IcebergNamespace &ns,
                                                        const string &content_type, const string &hash) {
	// 'entry.namespace' is the key without its last element, joined with '.'
	auto filter = StringUtil::Format("entry.contentType == %s && entry.namespace == %s", CELString(content_type),
	                                 CELString(StringUtil::Join(ns.levels, ".")));
	vector<vector<string>> result;
	string page_token;
	while (true) {
		auto builder = IRCEndpointBuilder::FromURL(TreeUrl(hash) + "/entries");
		builder.SetParam("filter", IRCPathComponent::RegularComponent(filter));
		builder.SetParam("max-records", IRCPathComponent::RegularComponent(PAGE_SIZE));
		if (!page_token.empty()) {
			builder.SetParam("page-token", IRCPathComponent::RegularComponent(page_token));
		}
		HTTPHeaders headers(*context.db);
		headers.InsertIfAbsent("Accept", "application/json");
		auto response = authorization->Request(RequestType::GET_REQUEST, context, builder, headers);
		auto document = ParseResponse(*response, "the entries of '" + ns.ToString() + "'");
		auto root = document->GetRoot();
		auto entries = root.GetMember("entries");
		if (entries.IsValid() && entries.IsArray()) {
			entries.IterateArray([&](JSONValue entry) {
				auto key = ParseKey(entry.GetMember("name"));
				// The filter already selects these; checking again keeps a server that ignores it from leaking
				// entries of other namespaces into the listing
				if (key.size() != ns.levels.size() + 1 || GetStringMember(entry, "type") != content_type) {
					return;
				}
				if (!std::equal(ns.levels.begin(), ns.levels.end(), key.begin())) {
					return;
				}
				result.push_back(std::move(key));
			});
		}
		auto has_more = root.GetMember("hasMore");
		page_token = GetStringMember(root, "token");
		if (!has_more.IsValid() || !has_more.GetBoolean() || page_token.empty()) {
			break;
		}
	}
	return result;
}

void IcebergNessieMetastore::Commit(ClientContext &context, const string &expected_hash, const string &message,
                                    JSONWriter &writer, JSONMutableValue operations) {
	auto authors = writer.CreateArray();
	authors.AppendString(author);
	auto commit_meta = writer.CreateObject();
	commit_meta.AddString("message", message);
	commit_meta.Add("authors", authors);
	auto body = writer.CreateObject();
	body.Add("commitMeta", commit_meta);
	body.Add("operations", operations);
	writer.SetRoot(body);

	auto response =
	    Request(context, RequestType::POST_REQUEST, TreeUrl(expected_hash) + "/history/commit", writer.ToString());
	if (!response->HasRequestError() && response->status == HTTPStatusCode::Conflict_409) {
		// Another commit changed one of the keys since 'expected_hash'. Nothing was applied, so this can be retried.
		throw TransactionException("Nessie rejected the commit on branch '%s' because of a concurrent change: %s",
		                           branch, response->body);
	}
	if (!response->HasRequestError() && (response->status == HTTPStatusCode::BadRequest_400 ||
	                                      response->status == HTTPStatusCode::NotFound_404 ||
	                                      response->status == HTTPStatusCode::Forbidden_403 ||
	                                      response->status == HTTPStatusCode::Unauthorized_401)) {
		// Nessie checked the commit and refused it: definitely not applied
		throw InvalidInputException("Nessie rejected the commit on branch '%s' (HTTP %d): %s", branch,
		                            static_cast<int>(response->status), ErrorMessage(response->body));
	}
	// A lost response or a server error can follow an applied commit; the commit runner reports the outcome unknown
	ParseResponse(*response, "commit on branch '" + branch + "'");
}

string IcebergNessieMetastore::DefaultNamespaceLocation(const IcebergNamespace &ns) const {
	return warehouse + "/" + StringUtil::Join(ns.levels, "/");
}

bool IcebergNessieMetastore::NamespaceExists(ClientContext &context, const IcebergNamespace &ns) {
	if (ns.levels.empty()) {
		return true;
	}
	IcebergNessieContent content;
	return GetContent(context, NamespaceKey(ns), string(), content) && content.type == NAMESPACE;
}

vector<IcebergNamespace> IcebergNessieMetastore::ListNamespaces(ClientContext &context,
                                                                const IcebergNamespace &parent) {
	vector<IcebergNamespace> result;
	for (auto &key : ListKeys(context, parent, NAMESPACE, string())) {
		result.emplace_back(std::move(key));
	}
	return result;
}

IcebergCatalogResult<case_insensitive_map_t<string>>
IcebergNessieMetastore::LoadNamespaceProperties(ClientContext &context, const IcebergNamespace &ns) {
	// A namespace created earlier in the same transaction isn't on the branch yet: like the SQL catalog, report the
	// properties it is created with
	IcebergNessieContent content;
	if (!GetContent(context, NamespaceKey(ns), string(), content) || content.type != NAMESPACE) {
		return NewNamespaceProperties(ns);
	}
	auto properties = std::move(content.properties);
	if (!properties.count("location") && !warehouse.empty()) {
		properties.emplace("location", DefaultNamespaceLocation(ns));
	}
	return properties;
}

case_insensitive_map_t<string> IcebergNessieMetastore::NewNamespaceProperties(const IcebergNamespace &ns) const {
	case_insensitive_map_t<string> properties;
	if (!warehouse.empty()) {
		properties.emplace("location", DefaultNamespaceLocation(ns));
	}
	return properties;
}

vector<IcebergListedEntry> IcebergNessieMetastore::ListEntries(ClientContext &context, const IcebergNamespace &ns,
                                                               IcebergEntryKind kind) {
	vector<IcebergListedEntry> result;
	for (auto &key : ListKeys(context, ns, ContentType(kind), string())) {
		IcebergListedEntry entry;
		entry.name = key.back();
		entry.kind = kind;
		result.push_back(std::move(entry));
	}
	return result;
}

string IcebergNessieMetastore::LookupMetadataLocation(ClientContext &context, const IcebergEntryId &id,
                                                      IcebergEntryKind kind) {
	IcebergNessieContent content;
	if (!GetContent(context, EntryKey(id), string(), content) || content.type != ContentType(kind)) {
		return string();
	}
	return content.metadata_location;
}

unique_ptr<IcebergMetastoreCommit> IcebergNessieMetastore::BeginCommit(ClientContext &context) {
	return make_uniq<IcebergNessieMetastoreCommit>(*this, context, GetBranchHash(context));
}

string IcebergNessieMetastore::WriteMetadata(ClientContext &context, IcebergMetastoreCommit &commit,
                                             const IcebergEntryId &id, IcebergTableMetadata &metadata,
                                             optional_ptr<const IcebergTableMetadata> base,
                                             const string &base_location) {
	auto location = IcebergMetastore::WriteMetadata(context, commit, id, metadata, base, base_location);
	IcebergNessieTableState state;
	if (metadata.current_snapshot_id) {
		state.snapshot_id = *metadata.current_snapshot_id;
	}
	state.schema_id = metadata.GetCurrentSchemaId();
	state.spec_id = metadata.default_spec_id;
	if (metadata.default_sort_order_id.IsValid()) {
		state.sort_order_id = NumericCast<int32_t>(metadata.default_sort_order_id.GetIndex());
	}
	// BeginCommit of this metastore creates every commit it is handed
	static_cast<IcebergNessieMetastoreCommit &>(commit).SetTableState(location, state);
	return location;
}

//===--------------------------------------------------------------------===//
// Commit
//===--------------------------------------------------------------------===//

IcebergNessieMetastoreCommit::IcebergNessieMetastoreCommit(IcebergNessieMetastore &metastore, ClientContext &context,
                                                           string base_hash_p)
    : metastore(metastore), context(context), base_hash(std::move(base_hash_p)) {
	operations = writer.CreateArray();
}

IcebergNessieMetastoreCommit::~IcebergNessieMetastoreCommit() {
}

void IcebergNessieMetastoreCommit::SetTableState(const string &metadata_location, IcebergNessieTableState state) {
	table_states[metadata_location] = state;
}

bool IcebergNessieMetastoreCommit::Lookup(const vector<string> &key, IcebergNessieContent &result) {
	if (deleted.count(key)) {
		return false;
	}
	auto entry = changed.find(key);
	if (entry != changed.end()) {
		result = entry->second;
		return true;
	}
	return metastore.GetContent(context, key, base_hash, result);
}

IcebergNessieContent IcebergNessieMetastoreCommit::LookupEntry(const IcebergEntryId &id, IcebergEntryKind kind) {
	IcebergNessieContent content;
	if (!Lookup(IcebergNessieMetastore::EntryKey(id), content) ||
	    content.type != IcebergNessieMetastore::ContentType(kind)) {
		throw CatalogException("%s %s does not exist", kind == IcebergEntryKind::VIEW ? "View" : "Table",
		                       id.ToString());
	}
	return content;
}

void IcebergNessieMetastoreCommit::AddPut(const vector<string> &key, JSONMutableValue content) {
	auto operation = writer.CreateObject();
	operation.AddString("type", "PUT");
	operation.Add("key", KeyJSON(writer, key));
	operation.Add("content", content);
	operations.Append(operation);
	operation_count++;
	deleted.erase(key);
	changed_names.push_back(KeyToString(key));
}

void IcebergNessieMetastoreCommit::AddDelete(const vector<string> &key) {
	auto operation = writer.CreateObject();
	operation.AddString("type", "DELETE");
	operation.Add("key", KeyJSON(writer, key));
	operations.Append(operation);
	operation_count++;
	changed.erase(key);
	deleted.insert(key);
	changed_names.push_back(KeyToString(key));
}

JSONMutableValue IcebergNessieMetastoreCommit::TableContent(IcebergEntryKind kind, const string &content_id,
                                                            const string &metadata_location) {
	if (kind == IcebergEntryKind::VIEW) {
		throw NotImplementedException("Iceberg views are not supported in a Nessie catalog (CATALOG_TYPE 'nessie') "
		                              "yet");
	}
	auto content = writer.CreateObject();
	content.AddString("type", ICEBERG_TABLE);
	if (!content_id.empty()) {
		// Replacing content requires its id; a new table gets one from Nessie
		content.AddString("id", content_id);
	}
	content.AddString("metadataLocation", metadata_location);
	IcebergNessieTableState state;
	auto entry = table_states.find(metadata_location);
	if (entry != table_states.end()) {
		state = entry->second;
	}
	content.Add("snapshotId", writer.CreateSignedInteger(state.snapshot_id));
	content.Add("schemaId", writer.CreateSignedInteger(state.schema_id));
	content.Add("specId", writer.CreateSignedInteger(state.spec_id));
	content.Add("sortOrderId", writer.CreateSignedInteger(state.sort_order_id));
	return content;
}

JSONMutableValue IcebergNessieMetastoreCommit::NamespaceContent(const IcebergNamespace &ns, const string &content_id,
                                                                const case_insensitive_map_t<string> &properties) {
	auto content = writer.CreateObject();
	content.AddString("type", NAMESPACE);
	if (!content_id.empty()) {
		content.AddString("id", content_id);
	}
	auto elements = writer.CreateArray();
	for (auto &level : ns.levels) {
		elements.AppendString(level);
	}
	content.Add("elements", elements);
	auto properties_json = writer.CreateObject();
	for (auto &property : properties) {
		properties_json.AddString(property.first, property.second);
	}
	content.Add("properties", properties_json);
	return content;
}

bool IcebergNessieMetastoreCommit::NamespaceExists(const IcebergNamespace &ns) {
	if (ns.levels.empty()) {
		return true;
	}
	IcebergNessieContent content;
	return Lookup(IcebergNessieMetastore::NamespaceKey(ns), content) && content.type == NAMESPACE;
}

void IcebergNessieMetastoreCommit::CreateNamespace(const IcebergNamespace &ns) {
	auto key = IcebergNessieMetastore::NamespaceKey(ns);
	IcebergNessieContent existing;
	if (Lookup(key, existing)) {
		throw CatalogException("Namespace %s already exists", ns.ToString());
	}
	IcebergNessieContent content;
	content.type = NAMESPACE;
	AddPut(key, NamespaceContent(ns, string(), content.properties));
	changed[key] = std::move(content);
}

void IcebergNessieMetastoreCommit::UpdateNamespaceProperties(const IcebergNamespacePropertyUpdate &update) {
	auto key = IcebergNessieMetastore::NamespaceKey(update.ns);
	IcebergNessieContent content;
	if (!Lookup(key, content) || content.type != NAMESPACE) {
		throw CatalogException("Namespace %s does not exist", update.ns.ToString());
	}
	for (auto &removal : update.removals) {
		content.properties.erase(removal);
	}
	for (auto &property : update.updates) {
		content.properties[property.first] = property.second;
	}
	AddPut(key, NamespaceContent(update.ns, content.id, content.properties));
	changed[key] = std::move(content);
}

void IcebergNessieMetastoreCommit::DropNamespace(const IcebergNamespace &ns) {
	auto key = IcebergNessieMetastore::NamespaceKey(ns);
	IcebergNessieContent content;
	if (!Lookup(key, content) || content.type != NAMESPACE) {
		throw CatalogException("Namespace %s does not exist", ns.ToString());
	}
	// Nessie refuses to delete a namespace that still has children, but only when the commit is applied. Check here
	// so the error is the one a metastore reports, before anything is published.
	for (auto type : {ICEBERG_TABLE, ICEBERG_VIEW, NAMESPACE}) {
		for (auto &child : metastore.ListKeys(context, ns, type, base_hash)) {
			if (!deleted.count(child)) {
				throw CatalogException("Namespace %s is not empty", ns.ToString());
			}
		}
	}
	for (auto &entry : changed) {
		auto &child = entry.first;
		if (child.size() == key.size() + 1 && std::equal(key.begin(), key.end(), child.begin())) {
			throw CatalogException("Namespace %s is not empty", ns.ToString());
		}
	}
	AddDelete(key);
}

string IcebergNessieMetastoreCommit::LoadMetadataLocation(const IcebergEntryId &id, IcebergEntryKind kind) {
	IcebergNessieContent content;
	if (!Lookup(IcebergNessieMetastore::EntryKey(id), content) ||
	    content.type != IcebergNessieMetastore::ContentType(kind)) {
		return string();
	}
	return content.metadata_location;
}

void IcebergNessieMetastoreCommit::CreateEntry(const IcebergEntryId &id, IcebergEntryKind kind,
                                               const string &metadata_location) {
	auto key = IcebergNessieMetastore::EntryKey(id);
	IcebergNessieContent existing;
	if (Lookup(key, existing)) {
		throw CatalogException("%s %s already exists", existing.type == ICEBERG_VIEW ? "View" : "Table",
		                       id.ToString());
	}
	AddPut(key, TableContent(kind, string(), metadata_location));
	IcebergNessieContent content;
	content.type = IcebergNessieMetastore::ContentType(kind);
	content.metadata_location = metadata_location;
	changed[key] = std::move(content);
}

void IcebergNessieMetastoreCommit::SwapMetadataLocation(const IcebergEntryId &id, IcebergEntryKind kind,
                                                        const string &base_location, const string &new_location) {
	auto key = IcebergNessieMetastore::EntryKey(id);
	IcebergNessieContent content;
	if (!Lookup(key, content) || content.type != IcebergNessieMetastore::ContentType(kind)) {
		throw TransactionException("%s %s was dropped by a concurrent transaction",
		                           kind == IcebergEntryKind::VIEW ? "View" : "Table", id.ToString());
	}
	if (content.metadata_location != base_location) {
		throw TransactionException("%s %s was changed by a concurrent transaction: it points at '%s', not at '%s'",
		                           kind == IcebergEntryKind::VIEW ? "View" : "Table", id.ToString(),
		                           content.metadata_location, base_location);
	}
	AddPut(key, TableContent(kind, content.id, new_location));
	content.metadata_location = new_location;
	changed[key] = std::move(content);
}

void IcebergNessieMetastoreCommit::DropEntry(const IcebergEntryId &id, IcebergEntryKind kind) {
	auto key = IcebergNessieMetastore::EntryKey(id);
	LookupEntry(id, kind);
	AddDelete(key);
}

void IcebergNessieMetastoreCommit::RenameEntry(const IcebergEntryId &id, IcebergEntryKind kind,
                                               const string &new_name) {
	auto content = LookupEntry(id, kind);
	IcebergEntryId new_id(id.ns, new_name);
	auto new_key = IcebergNessieMetastore::EntryKey(new_id);
	IcebergNessieContent existing;
	if (Lookup(new_key, existing)) {
		throw CatalogException("Cannot rename %s to %s: an entry with that name already exists", id.ToString(),
		                       new_id.ToString());
	}
	// Nessie renames by deleting the old key and putting the same content (with its id) under the new key, in one
	// commit
	auto old_key = IcebergNessieMetastore::EntryKey(id);
	JSONParseError parse_error;
	auto document = JSONDocument::TryParse(content.json.c_str(), content.json.size(), parse_error);
	AddDelete(old_key);
	if (document) {
		AddPut(new_key, writer.CreateCopy(document->GetRoot()));
	} else {
		AddPut(new_key, TableContent(kind, content.id, content.metadata_location));
	}
	changed[new_key] = std::move(content);
}

void IcebergNessieMetastoreCommit::Finish() {
	if (operation_count == 0) {
		return;
	}
	string message = "DuckDB commit";
	if (!changed_names.empty()) {
		std::sort(changed_names.begin(), changed_names.end());
		changed_names.erase(std::unique(changed_names.begin(), changed_names.end()), changed_names.end());
		message += ": " + StringUtil::Join(changed_names, ", ");
	}
	// A 409 throws a TransactionException and a refusal an InvalidInputException: nothing was applied, so the commit
	// runner retries or fails the attempt. Any other error can follow an applied commit; the runner then reconciles
	// the attempted entries against Nessie (LookupMetadataLocation) to tell whether it was.
	metastore.Commit(context, base_hash, message, writer, operations);
}

void IcebergNessieMetastoreCommit::Abort() {
	// Nothing was published before Finish(): the buffered operations are dropped with the attempt
}

} // namespace duckdb
