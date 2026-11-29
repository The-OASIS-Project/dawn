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
# Sharing a document with every user is an admin's call; its owner may stop
# sharing it.

from dawn_client import Client
from fake_llm import FakeLLM
from instance import LOCAL_LLM_PORT, WEBUI_PORT, LiveTestCase

MEMBER = "member"
MEMBER_PASSWORD = "member-password-1"


class TestDocumentSharing(LiveTestCase):
    @classmethod
    def setUpClass(cls):
        cls.local = FakeLLM(LOCAL_LLM_PORT, "fake-local")
        cls.start_instance(
            {"llm": {"type": "local"},
             "llm.local": {"endpoint": f"http://127.0.0.1:{LOCAL_LLM_PORT}",
                           "model": "fake-local"},
             # A note is embedded when it is saved; memory starts the embedding engine.
             "memory": {"enabled": True}},
            fakes=[cls.local])
        cls.client.send("create_user", {"username": MEMBER, "password": MEMBER_PASSWORD,
                                        "is_admin": False})
        created = cls.client.wait_for("create_user_response", 10)
        assert created.get("success"), created
        cls.member = Client(WEBUI_PORT, MEMBER, MEMBER_PASSWORD)
        cls.addClassCleanup(cls.member.close)
        cls.member.send("doc_library_note_save", {"label": "Shelf", "text": "Top shelf, left."})
        saved = cls.member.wait_for("doc_library_note_save_response", 30)
        assert saved.get("success"), saved
        cls.note_id = saved["id"]

    def set_global(self, client, value):
        client.send("doc_library_toggle_global", {"id": self.note_id, "is_global": value})
        return client.wait_for("doc_library_toggle_global_response", 10)

    def is_global(self):
        return self.inst.db("SELECT is_global FROM documents WHERE id = ?", (self.note_id,))[0][0]

    def test_1_owner_cannot_share(self):
        reply = self.set_global(self.member, True)
        self.assertFalse(reply["success"])
        self.assertEqual("Permission denied", reply["error"])
        self.assertEqual(0, self.is_global())

    def test_2_admin_shares(self):
        self.assertTrue(self.set_global(self.client, True)["success"])
        self.assertEqual(1, self.is_global())

    def test_3_owner_stops_sharing(self):
        self.assertTrue(self.set_global(self.member, False)["success"])
        self.assertEqual(0, self.is_global())
