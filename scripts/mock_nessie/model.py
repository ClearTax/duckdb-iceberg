"""In-memory model of the Nessie v2 API subset that CATALOG_TYPE 'nessie' uses (Python standard library).

Every commit stores the full content map, so a read at any hash and the conflict check are exact. Table names
containing a fault marker make a commit fail on purpose:

- ``__conflict_once``: the first commit touching the key answers 409 without applying, later ones succeed
- ``__conflict_on_update``: like ``__conflict_once``, for the first commit that updates existing content
- ``__reject``: the commit answers 400 without applying
- ``__fail_after_apply``: the first commit touching the key is applied, then answers 500
"""

import itertools
import re
import secrets
import threading
import uuid


CONTENT_TYPES = ("ICEBERG_TABLE", "ICEBERG_VIEW", "NAMESPACE")
FILTER = re.compile(r"^entry\.contentType == '((?:[^'\\]|\\.)*)' && entry\.namespace == '((?:[^'\\]|\\.)*)'$")


class NessieError(Exception):
    def __init__(self, status, message, error_code=None):
        super().__init__(message)
        self.status = status
        self.message = message
        self.error_code = error_code or {400: "BAD_REQUEST", 404: "REFERENCE_NOT_FOUND", 409: "REFERENCE_CONFLICT"}.get(
            status, "UNKNOWN"
        )

    def body(self):
        return {"status": self.status, "reason": self.error_code, "message": self.message, "errorCode": self.error_code}


def _unescape(literal):
    return re.sub(r"\\(.)", r"\1", literal)


def _key(json_key):
    elements = json_key.get("elements") if isinstance(json_key, dict) else None
    if not isinstance(elements, list) or not elements or not all(isinstance(e, str) and e for e in elements):
        raise NessieError(400, f"Invalid content key: {json_key!r}")
    return tuple(elements)


def _key_json(key):
    return {"elements": list(key)}


class NessieModel:
    def __init__(self, page_size=2):
        self.lock = threading.Lock()
        self.page_size = page_size
        root = self._new_hash()
        self.contents = {root: {}}
        self.refs = {"main": ["BRANCH", root], "dev": ["BRANCH", root], "release_tag": ["TAG", root]}
        self.fired = set()
        self.sequence = itertools.count(1)
        self.requests = []
        self.commits = []

    @staticmethod
    def _new_hash():
        return secrets.token_hex(8)

    def _reference(self, name):
        kind, ref_hash = self.refs[name]
        return {"type": kind, "name": name, "hash": ref_hash}

    def _resolve(self, ref):
        name, _, ref_hash = ref.partition("@")
        if name not in self.refs:
            raise NessieError(404, f"Named reference '{name}' not found")
        if not ref_hash:
            ref_hash = self.refs[name][1]
        if ref_hash not in self.contents:
            raise NessieError(404, f"Commit '{ref_hash}' not found", "REFERENCE_NOT_FOUND")
        return name, ref_hash

    def record(self, method, path, query):
        with self.lock:
            self.requests.append({"seq": next(self.sequence), "method": method, "path": path, "query": query})

    # --- reads ---

    def get_reference(self, ref):
        with self.lock:
            name, _ = self._resolve(ref)
            return {"reference": self._reference(name)}

    def get_contents(self, ref, body):
        with self.lock:
            name, ref_hash = self._resolve(ref)
            state = self.contents[ref_hash]
            result = []
            for json_key in body.get("requestedKeys") or []:
                key = _key(json_key)
                if key in state:
                    result.append({"key": _key_json(key), "content": state[key]})
            effective = self._reference(name)
            effective["hash"] = ref_hash
            return {"contents": result, "effectiveReference": effective}

    def get_entries(self, ref, query):
        with self.lock:
            _, ref_hash = self._resolve(ref)
            match = FILTER.match(query.get("filter", ""))
            if not match:
                raise NessieError(400, f"Unsupported entries filter: {query.get('filter')!r}")
            content_type, namespace = _unescape(match[1]), _unescape(match[2])
            keys = sorted(
                key
                for key, content in self.contents[ref_hash].items()
                if content["type"] == content_type and ".".join(key[:-1]) == namespace
            )
            offset = int(query.get("page-token") or 0)
            size = min(int(query.get("max-records") or 250), self.page_size)
            page = keys[offset : offset + size]
            more = offset + size < len(keys)
            entries = [
                {"type": content_type, "name": _key_json(key), "contentId": self.contents[ref_hash][key]["id"]}
                for key in page
            ]
            result = {"entries": entries, "hasMore": more}
            if more:
                result["token"] = str(offset + size)
            return result

    # --- commits ---

    def commit(self, ref, body):
        with self.lock:
            name, expected = ref.partition("@")[0], ref.partition("@")[2]
            if name not in self.refs:
                raise NessieError(404, f"Named reference '{name}' not found")
            if self.refs[name][0] != "BRANCH":
                raise NessieError(400, f"Reference '{name}' is a tag; only branches can be committed to")
            if not expected:
                raise NessieError(400, "A commit needs the expected hash of the branch")
            if expected not in self.contents:
                raise NessieError(404, f"Commit '{expected}' not found")
            operations = body.get("operations")
            if not isinstance(operations, list) or not operations:
                raise NessieError(400, "A commit needs at least one operation")
            message = (body.get("commitMeta") or {}).get("message", "")
            head = self.refs[name][1]
            base_state, head_state = self.contents[expected], self.contents[head]

            parsed = []
            for operation in operations:
                key = _key(operation.get("key"))
                if operation.get("type") not in ("PUT", "DELETE"):
                    raise NessieError(400, f"Unsupported operation type {operation.get('type')!r}")
                parsed.append((operation["type"], key, operation.get("content")))
            keys = [key for _, key, _ in parsed]
            if len(set(keys)) != len(keys):
                raise NessieError(400, "A key appears in more than one operation of the commit")

            # Conflict: a key of this commit changed between the expected hash and the head
            changed = [key for key in keys if base_state.get(key) != head_state.get(key)]
            if changed:
                raise NessieError(409, f"Key '{'.'.join(changed[0])}' has conflicting changes", "REFERENCE_CONFLICT")
            for key in keys:
                if "__conflict_once" in key[-1] and key not in self.fired:
                    self.fired.add(key)
                    raise NessieError(409, f"Injected conflict on '{'.'.join(key)}'", "REFERENCE_CONFLICT")
                if "__conflict_on_update" in key[-1] and key in head_state and ("update", key) not in self.fired:
                    self.fired.add(("update", key))
                    raise NessieError(409, f"Injected conflict on '{'.'.join(key)}'", "REFERENCE_CONFLICT")
                if "__reject" in key[-1]:
                    raise NessieError(400, f"Injected rejection of '{'.'.join(key)}'")

            state = dict(head_state)
            deleted_ids = {}
            for kind, key, _ in parsed:
                if kind == "DELETE":
                    if key not in state:
                        raise NessieError(409, f"Key '{'.'.join(key)}' does not exist", "KEY_DOES_NOT_EXIST")
                    removed = state.pop(key)
                    deleted_ids[removed["id"]] = removed
            added = []
            for kind, key, content in parsed:
                if kind != "PUT":
                    continue
                if not isinstance(content, dict) or content.get("type") not in CONTENT_TYPES:
                    raise NessieError(400, f"Invalid content for '{'.'.join(key)}'")
                content = dict(content)
                existing = state.get(key)
                content_id = content.get("id")
                if existing:
                    if content_id is None:
                        raise NessieError(409, f"Key '{'.'.join(key)}' already exists", "KEY_EXISTS")
                    if content_id != existing["id"] or content["type"] != existing["type"]:
                        raise NessieError(400, f"Content id or type of '{'.'.join(key)}' does not match")
                elif content_id is not None:
                    # Reusing an id is only valid for the content a DELETE of this commit removed (a rename)
                    if content_id not in deleted_ids or deleted_ids[content_id]["type"] != content["type"]:
                        raise NessieError(400, f"New content for '{'.'.join(key)}' must not have a content id")
                else:
                    content["id"] = str(uuid.uuid4())
                if content["type"] in ("ICEBERG_TABLE", "ICEBERG_VIEW") and not content.get("metadataLocation"):
                    raise NessieError(400, f"'{'.'.join(key)}' has no metadataLocation")
                if content["type"] == "NAMESPACE" and content.get("elements", list(key)) != list(key):
                    raise NessieError(400, f"Namespace elements of '{'.'.join(key)}' do not match its key")
                state[key] = content
                added.append({"key": _key_json(key), "contentId": content["id"]})
            for key, content in state.items():
                if len(key) > 1 and state.get(key[:-1], {}).get("type") != "NAMESPACE":
                    raise NessieError(409, f"Namespace '{'.'.join(key[:-1])}' must exist", "NAMESPACE_ABSENT")
            for kind, key, _ in parsed:
                if kind == "DELETE" and any(len(k) > len(key) and k[: len(key)] == key for k in state):
                    raise NessieError(409, f"Namespace '{'.'.join(key)}' is not empty", "NAMESPACE_NOT_EMPTY")

            new_hash = self._new_hash()
            self.contents[new_hash] = state
            self.refs[name][1] = new_hash
            self.commits.append(
                {
                    "seq": next(self.sequence),
                    "branch": name,
                    "message": message,
                    "operations": [
                        {
                            "type": kind,
                            "key": ".".join(key),
                            "content_type": (content or {}).get("type"),
                            "content_id": state.get(key, {}).get("id") if kind == "PUT" else None,
                            "metadata_location": (content or {}).get("metadataLocation"),
                            "snapshot_id": (content or {}).get("snapshotId"),
                        }
                        for kind, key, content in parsed
                    ],
                }
            )
            for key in keys:
                if "__fail_after_apply" in key[-1] and key not in self.fired:
                    self.fired.add(key)
                    raise NessieError(500, f"Injected failure after applying '{'.'.join(key)}'", "UNKNOWN")
            reference = self._reference(name)
            return {"targetBranch": reference, "addedContents": added}
