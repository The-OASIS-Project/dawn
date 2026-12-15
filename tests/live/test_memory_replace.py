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
# Replace through the HTTP routes: a preview that changes nothing and says
# what goes; the Replace itself while another tab of the user pings (each
# ping answered within the hold, and timed); the export refused (409) while it
# runs; the copy of what was there downloaded (refused without a login or from
# another site, 404 before there is one) and put back row for row (rows an
# import of a file would tidy away included, counted in the database); version
# 1 refused; the audit rows; a copy a committed Replace left waiting found by
# the put back.

import json
import os
import sqlite3
import time

import requests

from dawn_client import Client
from fake_llm import FakeLLM
from instance import ADMIN_USER, LOCAL_LLM_PORT, WEBUI_PORT, LiveTestCase

# Made-up memory, every kind.
SEED = json.dumps({
    "version": 2, "format": "dawn_memory", "exported_at": 1700000000,
    "entities": [{"id": 7, "name": "Example Owner", "entity_type": "person",
                  "is_user_self": True},
                 {"id": 9, "name": "Example Corp", "entity_type": "org"}],
    "facts": [{"id": 101, "fact_text": "Example Owner works at Example Corp",
               "confidence": 0.95, "subject": 7},
              {"id": 88, "fact_text": "Example Owner worked at Acme", "subject": 7,
               "superseded_by": 101, "superseded_kind": 1}],
    "preferences": [{"category": "favorite drink", "value": "green tea"}],
    "summaries": [],
    "relations": [{"subject": 7, "relation": "works_at", "object": 9, "fact": 101}],
    "contacts": [{"entity": 9, "field_type": "phone", "value": "555-0100"}],
})

# Facts in the large file the Replace brings in (long enough to time).
LARGE_FACTS = 20000


def large_file():
    entities = [{"id": 1, "name": "Replacement Person", "entity_type": "person",
                 "is_user_self": True}]
    facts = [{"id": 10 + i, "fact_text": f"Replacement Person owns record number {i} " + "y" * 80,
              "subject": 1} for i in range(LARGE_FACTS)]
    relations = [{"subject": 1, "relation": "owns", "value": f"record {i}", "fact": 10 + i}
                 for i in range(0, LARGE_FACTS, 4)]
    return json.dumps({"version": 2, "format": "dawn_memory", "exported_at": int(time.time()),
                       "entities": entities, "facts": facts, "preferences": [],
                       "summaries": [], "relations": relations, "contacts": []})


ENTITY_REFS = ("alias_of", "subject", "object", "entity")
FACT_REFS = ("superseded_by", "merged_from", "fact", "closed_by", "merged_from_fact")


def content(file_bytes):
    """A version 2 file's memory, ids aside: each list's rows sorted, each
    reference written as what it names (an entity's name, a fact's text)."""
    data = json.loads(file_bytes)
    names = {e["id"]: e["name"] for e in data["entities"]}
    texts = {f["id"]: f["fact_text"] for f in data["facts"]}
    out = {}
    for kind in ("entities", "facts", "preferences", "summaries", "relations", "contacts"):
        rows = []
        for row in data[kind]:
            row = {k: v for k, v in row.items() if k != "id"}
            for k in ENTITY_REFS:
                if k in row:
                    row[k] = names[row[k]]
            for k in FACT_REFS:
                if k in row:
                    row[k] = texts[row[k]]
            rows.append(json.dumps(row, sort_keys=True))
        out[kind] = sorted(rows)
    return out


class TestMemoryReplace(LiveTestCase):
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

    def http(self, method, path, params=None, data=None, cookie=True, headers=None):
        h = {"Cookie": self.client.cookie} if cookie else {}
        h.update(headers or {})
        with requests.Session() as s:
            s.trust_env = False
            return s.request(method, f"{self.client.base}{path}", params=params, data=data,
                             headers=h, timeout=60)

    def post_import(self, params, body=None):
        r = self.http("POST", "/api/memory/import", params=params, data=body)
        self.assertEqual(202, r.status_code, r.text)
        return r.json()["import_id"]

    def frame(self, import_id, timeout=120):
        return self.client.wait_for("memory_import", timeout,
                                    lambda p: p.get("import_id") == import_id)

    def count(self, table):
        return self.inst.db(f"SELECT COUNT(*) FROM {table} WHERE user_id = ?",
                            (self.user_id,))[0][0]

    def export(self):
        r = self.http("GET", "/api/memory/export")
        self.assertEqual(200, r.status_code, r.text)
        return r.content

    def counts(self):
        """The user's rows of the six tables (a note's gloss aside)."""
        return {t: self.inst.db(f"SELECT COUNT(*) FROM {t} WHERE user_id = ?"
                                + (" AND note_doc_id IS NULL" if t == "memory_facts" else ""),
                                (self.user_id,))[0][0]
                for t in ("memory_facts", "memory_preferences", "memory_entities",
                          "memory_relations", "memory_summaries", "contacts")}

    def add_rows_as_stored(self):
        """Rows the store holds that an import of a file would tidy away: entities
        nothing names, two open values of a one-at-a-time relation, two identical
        closed relations.  Written into the instance's own database."""
        con = sqlite3.connect(f"{self.inst.run}/data/auth.db", timeout=30)
        try:
            owner = con.execute("SELECT id FROM memory_entities WHERE user_id = ? AND "
                                "is_user_self = 1", (self.user_id,)).fetchone()[0]
            for name, seen in (("Spare Lantern", 3), ("Spare Kettle", 1)):
                con.execute("INSERT INTO memory_entities (user_id, name, entity_type, "
                            "canonical_name, first_seen, last_seen, mention_count) VALUES "
                            "(?, ?, 'thing', ?, 1700000000, 1700000000, ?)",
                            (self.user_id, name, name.lower(), seen))
            rel = ("INSERT INTO memory_relations (user_id, subject_entity_id, relation, "
                   "object_value, confidence, created_at, valid_from, valid_to, mention_count, "
                   "outside) VALUES (?, ?, ?, ?, 0.8, 1700000000, ?, ?, 1, 0)")
            for value in ("Lisbon", "Porto"):
                con.execute(rel, (self.user_id, owner, "born_in", value, None, None))
            for _ in range(2):
                con.execute(rel, (self.user_id, owner, "visited", "Oslo", 1690000000,
                                  1695000000))
            con.commit()
        finally:
            con.close()

    def stats(self):
        self.client.send("get_memory_stats", {})
        return self.client.wait_for("get_memory_stats_response", 10)

    def test_0_no_copy_yet(self):
        frame = self.frame(self.post_import({"commit": "1", "as_in_file": "1"}, SEED))
        self.assertTrue(frame["success"], frame)
        r = self.http("GET", "/api/memory/export/saved")
        self.assertEqual(404, r.status_code, r.text)
        r = self.http("POST", "/api/memory/import",
                      params={"replace": "1", "from": "saved", "commit": "1"})
        self.assertEqual(404, r.status_code, r.text)
        self.assertNotIn("saved_copy", self.stats())
        self.add_rows_as_stored()
        self.__class__.original = self.export()
        self.__class__.original_counts = self.counts()

    def test_1_preview_changes_nothing_and_says_what_goes(self):
        facts = self.count("memory_facts")
        frame = self.frame(self.post_import({"replace": "1", "commit": "0", "as_in_file": "1"},
                                            large_file()))
        self.assertTrue(frame["success"], frame)
        self.assertFalse(frame["committed"])
        self.assertEqual({"facts": 1, "preferences": 1, "entities": 4, "relations": 5,
                          "summaries": 0, "contacts": 1}, frame["replace"]["removes"])
        self.assertTrue(frame["replace"]["saved"])
        self.assertEqual(LARGE_FACTS, frame["facts"]["added"])
        self.assertEqual(facts, self.count("memory_facts"))

    def test_2_replace_while_another_tab_pings(self):
        other = Client(WEBUI_PORT, ADMIN_USER, self.inst.password)
        try:
            import_id = self.post_import({"replace": "1", "commit": "1", "as_in_file": "1"},
                                         large_file())
            # The export waits for the Replace: refused while it runs.
            busy = self.http("GET", "/api/memory/export")
            self.assertEqual(409, busy.status_code, busy.text)
            longest = 0.0
            pings = 0
            done = None
            deadline = time.monotonic() + 120
            while done is None and time.monotonic() < deadline:
                t0 = time.monotonic()
                other.send("ping", {})
                other.wait_for("pong", 10)
                longest = max(longest, time.monotonic() - t0)
                pings += 1
                try:
                    done = self.client.wait_for("memory_import", 0.05,
                                                lambda p: p.get("import_id") == import_id)
                except TimeoutError:
                    pass
            print(f"\n  another tab's pings during the Replace: {pings}, longest "
                  f"{longest * 1000:.0f} ms")
            self.assertIsNotNone(done)
            self.assertTrue(done["success"], done.get("error"))
            self.assertTrue(done["replace"]["saved"])
            self.assertLess(longest, 6.0)  # a client that waits 6 s for a pong calls it lost
        finally:
            other.close()
        self.assertEqual(LARGE_FACTS, self.count("memory_facts"))
        log = self.inst.log()
        self.assertIn("memory_import: user", log)

    def test_3_the_copy_is_what_was_there(self):
        r = self.http("GET", "/api/memory/export/saved")
        self.assertEqual(200, r.status_code, r.text)
        self.assertRegex(r.headers["Content-Disposition"],
                         r'^attachment; filename="dawn-memory-before-replace-'
                         r'\d{4}-\d{2}-\d{2}\.json"$')
        self.assertEqual("no-store", r.headers.get("Cache-Control"))
        # The memory panel's stats say it is there, and until when.
        copy = self.stats()["saved_copy"]
        self.assertEqual(7 * 86400, copy["until"] - copy["at"])
        # The same file, but for when it was written (on the first line).
        self.assertEqual(self.original.split(b"\n", 1)[1], r.content.split(b"\n", 1)[1])

    def test_4_the_copy_is_refused_without_a_login_or_from_elsewhere(self):
        r = self.http("GET", "/api/memory/export/saved", cookie=False)
        self.assertEqual(401, r.status_code, r.text)
        r = self.http("GET", "/api/memory/export/saved",
                      headers={"Origin": "http://elsewhere.example"})
        self.assertEqual(403, r.status_code, r.text)

    def test_5_put_it_back(self):
        frame = self.frame(self.post_import({"replace": "1", "from": "saved", "commit": "1"}))
        self.assertTrue(frame["success"], frame.get("error"))
        self.assertTrue(frame["replace"]["from_saved"])
        for kind in ("entities", "relations"):
            self.assertEqual(0, frame[kind]["unused"] + frame[kind]["known"]
                             + frame[kind]["kept_current"], frame[kind])
        self.assertEqual(content(self.original), content(self.export()))
        self.assertEqual(self.original_counts, self.counts())
        # Putting back keeps a copy too: of what it replaced.
        self.assertTrue(frame["replace"]["saved"])
        r = self.http("GET", "/api/memory/export/saved")
        self.assertEqual(200, r.status_code)
        self.assertEqual(LARGE_FACTS, len(json.loads(r.content)["facts"]))

    def test_6_version_1_is_refused(self):
        v1 = json.dumps({"version": 1, "format": "dawn_memory",
                         "facts": [{"fact_text": "A version one fact"}]})
        frame = self.frame(self.post_import({"replace": "1", "commit": "1"}, v1))
        self.assertFalse(frame["success"])
        self.assertIn("complete DAWN export", frame["error"])
        self.assertEqual(content(self.original), content(self.export()))

    def test_7_audit_log(self):
        rows = self.inst.db("SELECT event, username, details FROM auth_log "
                            "WHERE event IN ('MEMORY_REPLACED', 'MEMORY_EXPORTED') ORDER BY id")
        replaced = [r for r in rows if r[0] == "MEMORY_REPLACED"]
        self.assertEqual(3, len(replaced), rows)
        self.assertTrue(all(r[1] == ADMIN_USER for r in rows), rows)
        self.assertRegex(replaced[0][2], r"^complete, \d+ rows removed, \d+ rows added$")
        self.assertRegex(replaced[1][2],
                         r"^saved copy put back, complete, \d+ rows removed, \d+ rows added$")
        self.assertEqual("failed (nothing changed), 0 rows removed, 0 rows added", replaced[2][2])
        self.assertIn("saved copy", [r[2] for r in rows if r[0] == "MEMORY_EXPORTED"])

    def test_8_a_copy_left_waiting_is_found(self):
        # The copy's place taken by a directory: the Replace commits, and its copy
        # can't be put in place, so it waits as ".new".
        saved = f"{self.inst.run}/data/memory-exports/saved-u{self.user_id}.json"
        os.rename(saved, saved + ".before")
        os.mkdir(saved)
        frame = self.frame(self.post_import({"replace": "1", "commit": "1", "as_in_file": "1"},
                                            SEED))
        self.assertTrue(frame["success"], frame.get("error"))
        self.assertFalse(frame["replace"]["saved"])
        self.assertTrue(os.path.exists(saved + ".new"))
        os.rmdir(saved)  # the test's own directory
        # The put back's request settles the waiting copy first, so it is found.
        frame = self.frame(self.post_import({"replace": "1", "from": "saved", "commit": "0"}))
        self.assertTrue(frame["success"], frame.get("error"))
        self.assertFalse(os.path.exists(saved + ".new"))
        self.assertIn("saved_copy", self.stats())
