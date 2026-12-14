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
# A memory export is a download: GET /api/memory/export.  The JSON file is
# version 2 with every kind the store holds, served as an attachment and
# imported back as nothing new; the text file; no login, another site's
# request and an unknown format are refused; no file is left behind; a large
# file comes whole; an export while an import runs is refused (409); both are
# in the audit log; the retired export_memories request tells the page to
# reload.

import json
import os
import re

import requests

from fake_llm import FakeLLM
from instance import ADMIN_USER, LOCAL_LLM_PORT, LiveTestCase

# Made-up memory, every kind, imported first as the user's own backup.
SEED = json.dumps({
    "version": 2, "format": "dawn_memory", "exported_at": 1700000000,
    "entities": [{"id": 7, "name": "Example Owner", "entity_type": "person",
                  "is_user_self": True},
                 {"id": 9, "name": "Example Corp", "entity_type": "org"},
                 {"id": 10, "name": "ExampleCo", "entity_type": "org", "alias_of": 9}],
    "facts": [{"id": 101, "fact_text": "Example Owner works at Example Corp",
               "confidence": 0.95, "subject": 7},
              {"id": 88, "fact_text": "Example Owner worked at Acme", "subject": 7,
               "superseded_by": 101, "superseded_kind": 1}],
    "preferences": [{"category": "favorite drink", "value": "green tea",
                     "reinforcement_count": 3}],
    "summaries": [],
    "relations": [{"subject": 7, "relation": "works_at", "object": 9, "fact": 101},
                  {"subject": 7, "relation": "works_at", "value": "Acme", "fact": 88,
                   "valid_to": 1690000000, "closed_by": 101}],
    "contacts": [{"entity": 10, "field_type": "phone", "value": "555-0100"}],
})

DISPOSITION = re.compile(r'^attachment; filename="dawn-memory-\d{4}-\d{2}-\d{2}\.(json|txt)"$')


class TestMemoryExport(LiveTestCase):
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

    def get(self, params=None, cookie=True, headers=None):
        h = {"Cookie": self.client.cookie} if cookie else {}
        h.update(headers or {})
        with requests.Session() as s:
            s.trust_env = False
            return s.get(f"{self.client.base}/api/memory/export", params=params, headers=h,
                         timeout=30)

    def run_import(self, body):
        with requests.Session() as s:
            s.trust_env = False
            r = s.post(f"{self.client.base}/api/memory/import",
                       params={"commit": "1", "as_in_file": "1"}, data=body,
                       headers={"Cookie": self.client.cookie}, timeout=30)
        self.assertEqual(202, r.status_code, r.text)
        import_id = r.json()["import_id"]
        frame = self.client.wait_for("memory_import", 30,
                                     lambda p: p.get("import_id") == import_id)
        self.assertTrue(frame["success"], frame)
        return frame

    def count(self, sql):
        return self.inst.db(sql, (self.user_id,))[0][0]

    def export_dir(self):
        return os.path.join(self.inst.run, "data", "memory-exports")

    def test_1_json_is_version_2_with_every_kind(self):
        self.run_import(SEED)
        r = self.get({"format": "json"})
        self.assertEqual(200, r.status_code, r.text)
        self.assertTrue(r.headers["Content-Type"].startswith("application/json"))
        self.assertRegex(r.headers["Content-Disposition"], DISPOSITION)
        self.assertIn(".json", r.headers["Content-Disposition"])
        self.assertEqual("no-store", r.headers.get("Cache-Control"))
        data = r.json()
        self.assertEqual(2, data["version"])
        self.assertEqual("dawn_memory", data["format"])
        expected = {
            "facts": self.count("SELECT COUNT(*) FROM memory_facts WHERE user_id = ? "
                                "AND note_doc_id IS NULL"),
            "preferences": self.count("SELECT COUNT(*) FROM memory_preferences "
                                      "WHERE user_id = ?"),
            "entities": self.count("SELECT COUNT(*) FROM memory_entities WHERE user_id = ?"),
            "relations": self.count("SELECT COUNT(*) FROM memory_relations WHERE user_id = ?"),
            "summaries": self.count("SELECT COUNT(*) FROM memory_summaries WHERE user_id = ?"),
            "contacts": self.count("SELECT COUNT(*) FROM contacts WHERE user_id = ?"),
        }
        for kind, n in expected.items():
            self.assertEqual(n, len(data[kind]), kind)
        self.assertEqual({"facts": 2, "entities": 3, "relations": 2, "contacts": 1},
                         {k: expected[k] for k in ("facts", "entities", "relations",
                                                   "contacts")})
        # The file is the daemon's bytes, read whole: the next step imports them.
        self.__class__.exported = r.content

    def test_2_the_file_imports_back_as_nothing_new(self):
        frame = self.run_import(self.exported)
        for kind in ("facts", "preferences", "entities", "relations", "summaries", "contacts"):
            self.assertEqual(0, frame[kind]["added"], kind)

    def test_3_text(self):
        r = self.get({"format": "text"})
        self.assertEqual(200, r.status_code, r.text)
        self.assertTrue(r.headers["Content-Type"].startswith("text/plain"))
        self.assertRegex(r.headers["Content-Disposition"], DISPOSITION)
        self.assertIn(".txt", r.headers["Content-Disposition"])
        self.assertTrue(r.text.startswith("# My Memories\n"))
        self.assertIn("- favorite drink: green tea\n", r.text)

    def test_4_refused(self):
        r = self.get(cookie=False)
        self.assertEqual(401, r.status_code, r.text)
        r = self.get(headers={"Origin": "http://elsewhere.example"})
        self.assertEqual(403, r.status_code, r.text)
        r = self.get({"format": "xml"})
        self.assertEqual(400, r.status_code, r.text)

    def test_5_no_file_left_behind(self):
        self.assertEqual(200, self.get().status_code)
        self.assertEqual([], os.listdir(self.export_dir()))
        self.assertEqual(0o700, os.stat(self.export_dir()).st_mode & 0o777)

    def test_6_export_memories_is_retired(self):
        self.client.send("export_memories", {"format": "json"})
        reply = self.client.wait_for("export_memories_response", 10)
        self.assertFalse(reply.get("success"), reply)
        self.assertIn("reload", reply.get("error", "").lower())

    def test_7_a_large_file_comes_whole(self):
        # Megabytes, sent in many pieces from a file whose name is already gone.
        big = json.dumps({"version": 1, "format": "dawn_memory", "facts": [
            {"fact_text": f"Example Person owns record number {i} " + "x" * 120}
            for i in range(1000, 21000)]})
        self.run_import(big)
        r = self.get()
        self.assertEqual(200, r.status_code)
        self.assertGreater(len(r.content), 2_000_000)
        self.assertEqual(self.count("SELECT COUNT(*) FROM memory_facts WHERE user_id = ? "
                                    "AND note_doc_id IS NULL"), len(r.json()["facts"]))
        self.assertEqual([], os.listdir(self.export_dir()))

    def test_8_refused_while_an_import_runs(self):
        big = json.dumps({"version": 1, "format": "dawn_memory", "facts": [
            {"fact_text": f"Example Person owns token number {i}"} for i in range(40000, 70000)]})
        with requests.Session() as s:
            s.trust_env = False
            r = s.post(f"{self.client.base}/api/memory/import", params={"commit": "1"},
                       data=big, headers={"Cookie": self.client.cookie}, timeout=30)
        self.assertEqual(202, r.status_code, r.text)
        import_id = r.json()["import_id"]
        busy = self.get()
        self.assertEqual(409, busy.status_code, busy.text)
        self.assertIn("busy", busy.json()["error"])
        frame = self.client.wait_for("memory_import", 120,
                                     lambda p: p.get("import_id") == import_id)
        self.assertTrue(frame["success"], frame.get("error"))
        # The slot is free again: the export answers.
        self.assertEqual(200, self.get().status_code)

    def test_9_audit_log(self):
        rows = self.inst.db("SELECT event, username, details FROM auth_log "
                            "WHERE event IN ('MEMORY_EXPORTED', 'MEMORY_IMPORTED') ORDER BY id")
        exported = [r for r in rows if r[0] == "MEMORY_EXPORTED"]
        imported = [r for r in rows if r[0] == "MEMORY_IMPORTED"]
        self.assertTrue(exported and imported, rows)
        self.assertTrue(all(r[1] == ADMIN_USER for r in rows), rows)
        self.assertEqual({"json", "text"}, {r[2] for r in exported})
        # Counts only, never a memory's text.
        for r in imported:
            self.assertRegex(r[2], r"^(complete|stopped|failed), \d+ rows added$")
