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
# /api/auth/logout ends a login only on a POST.  An image or link that loads the
# path (markdown in a shown message) is a GET with no Origin or Referer, which
# the same-origin check lets through as a non-browser client, so any other
# method must be refused and leave the login as it was.

import requests

from dawn_client import COOKIE_NAME
from fake_llm import FakeLLM
from instance import ADMIN_USER, LOCAL_LLM_PORT, LiveTestCase

APP = "aurora"


class TestLogoutMethod(LiveTestCase):
    @classmethod
    def setUpClass(cls):
        cls.local = FakeLLM(LOCAL_LLM_PORT, "fake-local")
        cls.start_instance(
            {"llm": {"type": "local"},
             "llm.local": {"endpoint": f"http://127.0.0.1:{LOCAL_LLM_PORT}",
                           "model": "fake-local"}},
            fakes=[cls.local])
        cls.base = cls.client.base
        cls.origin = cls.base  # http://127.0.0.1:<port>: the Host the requests send

    def request(self, method, path, cookie, headers=None, **kw):
        h = {"Cookie": cookie}
        h.update(headers or {})
        with requests.Session() as s:
            s.trust_env = False
            return s.request(method, f"{self.base}{path}", headers=h, timeout=10, **kw)

    def login(self, app=None):
        """A fresh login (of @p app); returns its Cookie header value."""
        name = f"{COOKIE_NAME}_{app}" if app else COOKIE_NAME
        with requests.Session() as s:
            s.trust_env = False
            csrf = s.get(f"{self.base}/api/auth/csrf", timeout=10).json()["csrf_token"]
            body = {"username": ADMIN_USER, "password": self.inst.password, "csrf_token": csrf}
            if app:
                body["app"] = app
            r = s.post(f"{self.base}/api/auth/login", json=body, timeout=10)
            self.assertTrue(r.json().get("success"), r.text)
            tok = s.cookies.get(name)
        self.assertTrue(tok, f"no {name} cookie")
        return f"{name}={tok}"

    def logged_in(self, cookie, app=None):
        path = f"/api/auth/status?app={app}" if app else "/api/auth/status"
        r = self.request("GET", path, cookie)
        self.assertEqual(200, r.status_code, r.text)
        return r.json()["authenticated"]

    def test_1_other_methods_are_refused_and_change_nothing(self):
        cookie = self.login()
        for method in ("GET", "HEAD", "PUT", "DELETE", "OPTIONS", "PATCH"):
            with self.subTest(method=method):
                r = self.request(method, "/api/auth/logout", cookie)
                self.assertEqual(405, r.status_code, r.text)
                self.assertEqual("POST", r.headers.get("Allow"))
                self.assertNotIn("Set-Cookie", r.headers)
                self.assertTrue(self.logged_in(cookie), f"{method} ended the login")
        # A GET of the app's logout, as an image in that app would load it
        r = self.request("GET", f"/api/auth/logout?app={APP}", cookie)
        self.assertEqual(405, r.status_code, r.text)
        self.assertTrue(self.logged_in(cookie))
        self.assertEqual(0, self.inst.db(
            "SELECT COUNT(*) FROM auth_log WHERE event = 'logout'")[0][0])

    def test_2_foreign_origin_post_is_refused(self):
        cookie = self.login()
        r = self.request("POST", "/api/auth/logout", cookie,
                         headers={"Origin": "http://attacker.example"})
        self.assertEqual(403, r.status_code, r.text)
        self.assertTrue(self.logged_in(cookie))

    def test_3_same_origin_post_ends_the_login(self):
        cookie = self.login()
        r = self.request("POST", "/api/auth/logout", cookie, headers={"Origin": self.origin})
        self.assertEqual(200, r.status_code, r.text)
        self.assertEqual({"success": True}, r.json())
        self.assertIn("Max-Age=0", r.headers.get("Set-Cookie", ""))
        self.assertFalse(self.logged_in(cookie))

    def test_4_post_with_a_body_ends_the_login(self):
        cookie = self.login()
        r = self.request("POST", "/api/auth/logout", cookie,
                         headers={"Origin": self.origin, "Content-Type": "application/json"},
                         data="{}")
        self.assertEqual(200, r.status_code, r.text)
        self.assertFalse(self.logged_in(cookie))

    def test_5_app_post_ends_only_that_apps_login(self):
        webui = self.login()
        app = self.login(APP)
        both = f"{webui}; {app}"
        r = self.request("POST", f"/api/auth/logout?app={APP}", both,
                         headers={"Origin": self.origin})
        self.assertEqual(200, r.status_code, r.text)
        self.assertFalse(self.logged_in(both, APP))
        self.assertTrue(self.logged_in(both))
