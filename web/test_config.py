import http.client
import json
import tempfile
import threading
import unittest
from pathlib import Path
from unittest.mock import patch

import server


class ConfigHttpTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.env_file = Path(directory.name) / ".env"
        state = patch.multiple(
            server, CONFIG=server.Config(), ENV_PATH=self.env_file,
            LEDGER=server.RoarLedger(), SHADOW_CACHE={"ts": 0.0, "payload": None, "err": None},
        )
        state.start()
        self.addCleanup(state.stop)

        self.httpd = server.ThreadingHTTPServer(("127.0.0.1", 0), server.DeciBooHandler)
        self.addCleanup(self.httpd.server_close)
        self.port = self.httpd.server_port
        self.origin = f"http://127.0.0.1:{self.port}"
        worker = threading.Thread(target=self.httpd.serve_forever, kwargs={"poll_interval": 0.01})
        worker.start()
        self.addCleanup(worker.join)
        self.addCleanup(self.httpd.shutdown)

    def request(self, method, headers=None, body=None):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=2)
        try:
            connection.request(method, "/api/config", body=body, headers=headers or {})
            response = connection.getresponse()
            self.assertIsNone(response.getheader("Access-Control-Allow-Origin"))
            return response.status, json.loads(response.read())
        finally:
            connection.close()

    def test_same_origin_json_updates_credentials_without_returning_token(self):
        self.assertEqual(self.request("GET")[0], 200)
        status, data = self.request(
            "POST", {"Origin": self.origin, "Content-Type": "application/json"},
            '{"clientId":"test-device-id-123", "token":"fixture-token", "topic":"deciboo/cmd"}',
        )
        self.assertEqual(status, 200)
        self.assertTrue(data["configured"])
        self.assertEqual(data["clientIdPreview"], "test-d...-123")
        self.assertNotIn("fixture-token", json.dumps(data))
        self.assertIn("NETPIE_TOKEN=fixture-token", self.env_file.read_text())
        local_headers = {"Host": f"localhost:{self.port}", "Sec-Fetch-Site": "same-origin"}
        self.assertTrue(self.request("GET", local_headers)[1]["configured"])

    def test_config_write_requires_an_origin_and_json(self):
        for headers, expected in (
            ({"Content-Type": "application/json"}, 403),
            ({"Origin": "null", "Content-Type": "application/json"}, 403),
            ({"Origin": "http://127.0.0.1:80", "Content-Type": "application/json"}, 403),
            ({"Origin": self.origin, "Content-Type": "text/plain"}, 415),
        ):
            with self.subTest(headers=headers):
                code, _ = self.request("POST", headers, '{"clientId":"fixture","token":"fixture"}')
                self.assertEqual(code, expected)
        self.assertFalse(self.env_file.exists())
        self.assertFalse(server.CONFIG.configured())

    def test_config_read_checks_browser_origin_and_listener_host(self):
        for headers in (
            {"Sec-Fetch-Site": "cross-site"},
            {"Origin": "https://other.example"},
            {"Host": f"other.example:{self.port}", "Origin": f"http://other.example:{self.port}"},
        ):
            with self.subTest(headers=headers):
                self.assertEqual(self.request("GET", headers)[0], 403)


if __name__ == "__main__":
    unittest.main()
