#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.
#
# By contributing to this project, you agree to license your contributions
# under the GPLv3 (or any later version) or any future licenses chosen by
# the project author(s).
#
# A memory import is an upload: POST /api/memory/import, answered 202 with an
# id, the result a memory_import frame.  The cap, an empty body, another job of
# the user's running, a preview that writes nothing, a commit, and the same
# file again adding nothing; a complete (version 2) file likewise.

import http.client
import json

import requests

from fake_llm import FakeLLM
from instance import ADMIN_USER, LOCAL_LLM_PORT, WEBUI_PORT, LiveTestCase

# Mirrors MEMORY_IMPORT_MAX_BYTES in include/memory/memory_import.h
MAX_BYTES = 32 * 1024 * 1024

V1_FILE = json.dumps({
    "version": 1, "format": "dawn_memory", "exported_at": 1700000000,
    "facts": [{"fact_text": "Example Person likes tea", "confidence": 0.9},
              {"fact_text": "Example Person lives near a lake"}],
    "preferences": [{"category": "drink", "value": "tea"}],
    "entities": [{"name": "Example Person", "entity_type": "person",
                  "relations": [{"relation": "likes", "object_name": "tea"}]}],
})


# A complete file: the user, an org and an alias of it, a fact with history, a
# preference, a relation, a contact.
V2_FILE = json.dumps({
    "version": 2, "format": "dawn_memory", "exported_at": 1700000000,
    "entities": [{"id": 7, "name": "Example Owner", "entity_type": "person",
                  "is_user_self": True},
                 {"id": 9, "name": "Example Corp", "entity_type": "org"},
                 {"id": 10, "name": "ExampleCo", "entity_type": "org", "alias_of": 9}],
    "facts": [{"id": 101, "fact_text": "Example Owner works at Example Corp",
               "confidence": 0.95, "subject": 7},
              {"id": 88, "fact_text": "Example Owner worked at Acme", "subject": 7,
               "superseded_by": 101, "superseded_kind": 1}],
    "preferences": [{"category": "seat", "value": "window", "reinforcement_count": 3}],
    "relations": [{"subject": 7, "relation": "works_at", "object": 9, "fact": 101}],
    "contacts": [{"entity": 10, "field_type": "phone", "value": "555-0100"}],
})


class TestMemoryImport(LiveTestCase):
    @classmethod
    def setUpClass(cls):
        cls.local = FakeLLM(LOCAL_LLM_PORT, "fake-local")
        cls.start_instance(
            {"llm": {"type": "local"},
             "llm.local": {"endpoint": f"http://127.0.0.1:{LOCAL_LLM_PORT}",
                           "model": "fake-local"},
             "memory": {"enabled": True}},
            fakes=[cls.local])
        cls.user_id = cls.inst.db("SELECT id FROM users WHERE username = ?", (ADMIN_USER,))[0][0]

    def post(self, body, commit, fmt=None, extra=None):
        params = {"commit": "1" if commit else "0"}
        if fmt:
            params["format"] = fmt
        params.update(extra or {})
        with requests.Session() as s:
            s.trust_env = False  # no proxy or netrc from the caller's environment
            return s.post(f"{self.client.base}/api/memory/import", params=params, data=body,
                          headers={"Cookie": self.client.cookie}, timeout=30)

    def run_import(self, body, commit, fmt=None, timeout=30, extra=None):
        r = self.post(body, commit, fmt, extra)
        self.assertEqual(202, r.status_code, r.text)
        reply = r.json()
        self.assertEqual(MAX_BYTES, reply["max_bytes"])
        frame = self.client.wait_for("memory_import", timeout,
                                     lambda p: p.get("import_id") == reply["import_id"])
        self.assertEqual(commit, frame["committed"])
        return frame

    def count(self, table):
        return self.inst.db(f"SELECT COUNT(*) FROM {table} WHERE user_id = ?",
                            (self.user_id,))[0][0]

    def test_1_cap_and_empty(self):
        conn = http.client.HTTPConnection("127.0.0.1", WEBUI_PORT, timeout=10)
        conn.putrequest("POST", "/api/memory/import?commit=0")
        conn.putheader("Cookie", self.client.cookie)
        conn.putheader("Content-Length", str(MAX_BYTES + 1))
        conn.endheaders()
        r = conn.getresponse()
        self.assertEqual(413, r.status)
        self.assertEqual(MAX_BYTES, json.loads(r.read())["max_bytes"])
        conn.close()

        r = self.post(b"", False)
        self.assertEqual(400, r.status_code, r.text)
        self.assertEqual("Empty file", r.json()["error"])

    def test_2_preview_writes_nothing(self):
        frame = self.run_import(V1_FILE, False)
        self.assertTrue(frame["success"], frame)
        self.assertEqual(2, frame["facts"]["added"])
        self.assertEqual(1, frame["preferences"]["added"])
        self.assertEqual({"entities": 1, "relations": 1}, frame["not_imported"])
        self.assertEqual(2, len(frame["sample"]))
        self.assertEqual(0, self.count("memory_facts"))
        self.assertEqual(0, self.count("memory_preferences"))

    def test_3_commit_then_again_adds_nothing(self):
        frame = self.run_import(V1_FILE, True)
        self.assertTrue(frame["success"], frame)
        self.assertEqual(2, frame["facts"]["added"])
        self.assertEqual(2, self.count("memory_facts"))
        self.assertEqual(1, self.count("memory_preferences"))
        self.assertEqual(0, self.count("memory_entities"))

        again = self.run_import(V1_FILE, True)
        self.assertEqual(0, again["facts"]["added"])
        self.assertEqual(2, again["facts"]["known"])
        self.assertEqual(1, again["preferences"]["known"])
        self.assertEqual(2, self.count("memory_facts"))

    def test_4_busy_while_another_import_runs(self):
        big = json.dumps({"version": 1, "format": "dawn_memory", "facts": [
            {"fact_text": f"Example Person owns record number {i}"} for i in range(1000, 31000)]})
        r = self.post(big, True)
        self.assertEqual(202, r.status_code, r.text)
        first = r.json()["import_id"]
        busy = self.post("- Example Person likes jam", False, "text")
        self.assertEqual(409, busy.status_code, busy.text)
        frame = self.client.wait_for("memory_import", 120, lambda p: p.get("import_id") == first)
        self.assertTrue(frame["success"], frame.get("error"))
        self.assertEqual(30000, frame["facts"]["added"])
        self.assertEqual(30002, self.count("memory_facts"))
        # The slot is free again once the frame is out.
        self.assertTrue(self.run_import("- Example Person likes jam", False, "text")["success"])

    def test_5_complete_file_then_again_adds_nothing(self):
        kinds = ("facts", "preferences", "entities", "relations", "summaries", "contacts")
        tables = ("memory_facts", "memory_preferences", "memory_entities", "memory_relations",
                  "contacts")
        before = {t: self.count(t) for t in tables}
        trust = {"as_in_file": "1"}
        preview = self.run_import(V2_FILE, False, extra=trust)
        self.assertTrue(preview["success"], preview)
        self.assertTrue(preview["as_in_file"])
        self.assertEqual(before, {t: self.count(t) for t in tables})

        frame = self.run_import(V2_FILE, True, extra=trust)
        self.assertTrue(frame["success"], frame)
        for kind in kinds:
            self.assertEqual(preview[kind], frame[kind], kind)
        self.assertEqual(2, frame["facts"]["added"])
        self.assertEqual(3, frame["entities"]["added"])
        self.assertEqual(1, frame["relations"]["added"])
        self.assertEqual(1, frame["contacts"]["added"])
        self.assertEqual(1, len(frame["attention"]["new_contacts"]))
        self.assertEqual(before["memory_entities"] + 3, self.count("memory_entities"))
        self.assertEqual(before["memory_relations"] + 1, self.count("memory_relations"))
        self.assertEqual(before["contacts"] + 1, self.count("contacts"))
        # The file's confidence, kept as written; the alias linked with its record.
        self.assertEqual([(95,)], self.inst.db(
            "SELECT CAST(ROUND(confidence * 100) AS INTEGER) FROM memory_facts "
            "WHERE user_id = ? AND fact_text = 'Example Owner works at Example Corp'",
            (self.user_id,)))
        self.assertEqual([(1,)], self.inst.db(
            "SELECT COUNT(*) FROM memory_entity_aliases WHERE user_id = ? AND reason = 'import'",
            (self.user_id,)))

        again = self.run_import(V2_FILE, True, extra=trust)
        self.assertTrue(again["success"], again)
        for kind in kinds:
            self.assertEqual(0, again[kind]["added"], kind)
        self.assertEqual(before["memory_facts"] + 2, self.count("memory_facts"))
        self.assertEqual(before["memory_entities"] + 3, self.count("memory_entities"))
