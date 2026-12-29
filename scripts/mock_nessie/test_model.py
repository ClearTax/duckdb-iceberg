"""Checks of the mock Nessie model's commit rules (python3 -m unittest scripts.mock_nessie.test_model)."""

import unittest

from .model import NessieError, NessieModel


def key(*elements):
    return {"elements": list(elements)}


def put(elements, content):
    return {"type": "PUT", "key": key(*elements), "content": content}


def table(location, content_id=None):
    content = {"type": "ICEBERG_TABLE", "metadataLocation": location, "snapshotId": -1}
    if content_id:
        content["id"] = content_id
    return content


def namespace(*elements, content_id=None):
    content = {"type": "NAMESPACE", "elements": list(elements), "properties": {}}
    if content_id:
        content["id"] = content_id
    return content


class NessieModelTest(unittest.TestCase):
    def setUp(self):
        self.model = NessieModel(page_size=2)

    def head(self, branch="main"):
        return self.model.get_reference(branch)["reference"]["hash"]

    def commit(self, operations, branch="main", expected=None):
        expected = expected or self.head(branch)
        return self.model.commit(f"{branch}@{expected}", {"commitMeta": {"message": "t"}, "operations": operations})

    def content(self, *elements, ref="main"):
        contents = self.model.get_contents(ref, {"requestedKeys": [key(*elements)]})["contents"]
        return contents[0]["content"] if contents else None

    def test_create_update_and_conflict(self):
        self.commit([put(["ns"], namespace("ns"))])
        base = self.head()
        self.commit([put(["ns", "a::b"], table("m1"))])
        table_id = self.content("ns", "a::b")["id"]
        self.commit([put(["ns", "a::b"], table("m2", table_id))])
        self.assertEqual(self.content("ns", "a::b")["metadataLocation"], "m2")
        # A commit based on a hash before the key changed conflicts
        with self.assertRaises(NessieError) as error:
            self.commit([put(["ns", "a::b"], table("m3", table_id))], expected=base)
        self.assertEqual(error.exception.status, 409)
        # A put without the id of existing content conflicts; a wrong id is refused
        with self.assertRaises(NessieError) as error:
            self.commit([put(["ns", "a::b"], table("m3"))])
        self.assertEqual(error.exception.status, 409)
        with self.assertRaises(NessieError) as error:
            self.commit([put(["ns", "a::b"], table("m3", "wrong"))])
        self.assertEqual(error.exception.status, 400)

    def test_reads_at_hash_and_branches(self):
        self.commit([put(["ns"], namespace("ns"))])
        before = self.head()
        self.commit([put(["ns", "t"], table("m1"))])
        self.assertIsNone(self.content("ns", "t", ref=f"main@{before}"))
        self.assertIsNone(self.content("ns", "t", ref="dev"))
        with self.assertRaises(NessieError) as error:
            self.commit([put(["x"], namespace("x"))], branch="release_tag")
        self.assertEqual(error.exception.status, 400)

    def test_rename_keeps_id(self):
        self.commit([put(["ns"], namespace("ns")), put(["ns", "t"], table("m1"))])
        content = self.content("ns", "t")
        self.commit([{"type": "DELETE", "key": key("ns", "t")}, put(["ns", "u"], content)])
        self.assertIsNone(self.content("ns", "t"))
        self.assertEqual(self.content("ns", "u")["id"], content["id"])
        # Reusing an id outside a rename is refused
        with self.assertRaises(NessieError) as error:
            self.commit([put(["ns", "v"], table("m1", content["id"]))])
        self.assertEqual(error.exception.status, 400)

    def test_namespaces(self):
        with self.assertRaises(NessieError) as error:
            self.commit([put(["missing", "t"], table("m1"))])
        self.assertEqual(error.exception.status, 409)
        self.commit([put(["ns"], namespace("ns")), put(["ns", "t"], table("m1"))])
        with self.assertRaises(NessieError) as error:
            self.commit([{"type": "DELETE", "key": key("ns")}])
        self.assertEqual(error.exception.status, 409)

    def test_entries_paging_and_filter(self):
        operations = [put(["ns"], namespace("ns"))] + [put(["ns", f"t{i}"], table(f"m{i}")) for i in range(5)]
        self.commit(operations)
        query = {"filter": "entry.contentType == 'ICEBERG_TABLE' && entry.namespace == 'ns'", "max-records": "250"}
        names, pages = [], 0
        while True:
            page = self.model.get_entries("main", query)
            pages += 1
            names += [entry["name"]["elements"][-1] for entry in page["entries"]]
            if not page["hasMore"]:
                break
            query["page-token"] = page["token"]
        self.assertEqual(names, [f"t{i}" for i in range(5)])
        self.assertEqual(pages, 3)
        with self.assertRaises(NessieError):
            self.model.get_entries("main", {"filter": "true"})

    def test_faults(self):
        self.commit([put(["ns"], namespace("ns"))])
        with self.assertRaises(NessieError) as error:
            self.commit([put(["ns", "t__conflict_once"], table("m1"))])
        self.assertEqual(error.exception.status, 409)
        self.commit([put(["ns", "t__conflict_once"], table("m1"))])
        with self.assertRaises(NessieError) as error:
            self.commit([put(["ns", "t__fail_after_apply"], table("m1"))])
        self.assertEqual(error.exception.status, 500)
        self.assertIsNotNone(self.content("ns", "t__fail_after_apply"))
        with self.assertRaises(NessieError) as error:
            self.commit([put(["ns", "t__reject"], table("m1"))])
        self.assertEqual(error.exception.status, 400)
        self.assertIsNone(self.content("ns", "t__reject"))


if __name__ == "__main__":
    unittest.main()
