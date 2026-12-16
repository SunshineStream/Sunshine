"""Test the OpenAPI generator against the Web UI routes."""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class OpenAPITest(unittest.TestCase):
    """Run the documentation tool in an isolated working tree."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        for name in (
            "scripts/generate_openapi.py",
            "dockle.toml",
            "src/confighttp.cpp",
            "docs/api.md",
        ):
            target = self.root / name
            target.parent.mkdir(exist_ok=True)
            shutil.copyfile(ROOT / name, target)
        self.output = self.root / "_site/openapi.json"

    def run_generator(self):
        return subprocess.run(
            [sys.executable, self.root / "scripts/generate_openapi.py"],
            cwd=self.root / "docs",
            env={**os.environ, "READTHEDOCS_VERSION": "preview"},
            text=True,
            capture_output=True,
            check=False,
        )

    def document(self):
        result = self.run_generator()
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(self.output.read_text(encoding="utf-8"))

    def test_reference_and_operations_match(self):
        spec = self.document()
        self.assertEqual(spec["openapi"], "3.1.0")
        self.assertEqual(spec["info"]["version"], "preview")
        operations = [
            op for path in spec["paths"].values() for op in path.values()
        ]
        source = (self.root / "src/confighttp.cpp").read_text(encoding="utf-8")
        self.assertEqual(len(operations), source.count("@api_examples{"))
        self.assertEqual(
            len(operations), len({op["operationId"] for op in operations})
        )
        self.assertEqual(
            set(spec["paths"]["/api/pin"]), {"get", "post", "delete"}
        )
        self.assertIn("post", spec["paths"]["/api/clients/unpair"])
        self.assertNotIn("/api/unpair", spec["paths"])
        self.assertEqual(self.document(), spec)

    def test_parameters_and_security(self):
        spec = self.document()
        paths = spec["paths"]
        self.assertEqual(spec["security"], [{"basicAuth": []}])
        self.assertEqual(paths["/api/configLocale"]["get"]["security"], [])
        self.assertIn({}, paths["/api/password"]["post"]["security"])
        params = paths["/api/apps/{index}"]["delete"]["parameters"]
        self.assertEqual(params[0]["in"], "path")
        self.assertTrue(params[0]["required"])
        self.assertEqual(
            params[0]["schema"], {"type": "integer", "minimum": 0}
        )
        self.assertIn({"$ref": "#/components/parameters/csrfToken"}, params)
        browse = paths["/api/browse"]["get"]["parameters"]
        self.assertEqual(
            {p["name"]: p["example"] for p in browse},
            {"path": "/home/user", "type": "directory"},
        )

    def test_examples_and_media_types(self):
        paths = self.document()["paths"]
        cancel = paths["/api/pin"]["delete"]["requestBody"]["content"][
            "application/json"
        ]
        self.assertIn("pairing_id", cancel["example"])
        self.assertNotIn("requestBody", paths["/api/apps/close"]["post"])
        update = paths["/api/clients/update"]["post"]["requestBody"][
            "content"
        ]["application/json"]
        self.assertEqual(
            update["schema"]["properties"]["enabled"]["type"], "boolean"
        )
        pending = paths["/api/pin"]["get"]["responses"]["200"]["content"][
            "application/json"
        ]
        pairings = pending["schema"]["properties"]["pairings"]
        self.assertEqual(
            pairings["items"]["properties"]["id"]["type"], "string"
        )
        self.assertIn(
            "text/plain",
            paths["/api/logs"]["get"]["responses"]["200"]["content"],
        )
        self.assertIn(
            "image/png",
            paths["/api/covers/{index}"]["get"]["responses"]["200"]["content"],
        )
        self.assertNotIn(
            "content", paths["/api/restart"]["post"]["responses"]["200"]
        )

    def test_drift_fails_before_writing_a_partial_spec(self):
        registration = (
            'server.resource[web_ui_route("^/api/logs$")]["GET"] = getLogs;'
        )
        cases = [
            (
                "docs/api.md",
                "## GET /api/permissions\n"
                "@copydoc confighttp::getPermissions()",
                "",
                "getPermissions",
            ),
            (
                "docs/api.md",
                "confighttp::getLogs()",
                "confighttp::getApps()",
                "registration",
            ),
            (
                "src/confighttp.cpp",
                "@api_examples{/api/clients/unpair",
                "@api_examples{/api/unpair",
                "Wrong example",
            ),
            (
                "src/confighttp.cpp",
                "covers/9999",
                "covers/abc",
                "Wrong example",
            ),
            (
                "src/confighttp.cpp",
                "/api/apps/([0-9]+)",
                "/api/apps/(.+)",
                "Unsupported API path",
            ),
            (
                "src/confighttp.cpp",
                "void getLogs(",
                "void renamedLogs(",
                "Missing @api_examples",
            ),
            (
                "src/confighttp.cpp",
                "@par Example response",
                "@par No example",
                "Missing example response",
            ),
            (
                "src/confighttp.cpp",
                "@brief Get a CSRF token",
                "Get a CSRF token",
                "Invalid API documentation",
            ),
            (
                "src/confighttp.cpp",
                registration,
                registration + "\n" + registration,
                "Duplicate route",
            ),
            (
                "src/confighttp.cpp",
                registration,
                registration.replace("getLogs;", "wrap(getLogs);"),
                "Unsupported API registration",
            ),
            (
                "src/confighttp.cpp",
                registration,
                registration
                + '\n    server.resource[web_ui_route("^/api/new$")]'
                '["GET"] = newHandler;',
                "newHandler",
            ),
        ]
        for filename, old, new, error in cases:
            with self.subTest(old=old):
                original = (ROOT / filename).read_text(encoding="utf-8")
                self.assertIn(old, original)
                target = self.root / filename
                target.write_text(
                    original.replace(old, new, 1), encoding="utf-8"
                )
                result = self.run_generator()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(error, result.stderr)
                self.assertFalse(self.output.exists())
                target.write_text(original, encoding="utf-8")

    def test_multiline_registration(self):
        source = self.root / "src/confighttp.cpp"
        route = 'server.resource[web_ui_route("^/api/logs$")]'
        self.assertIn(route, source.read_text())
        source.write_text(
            source.read_text().replace(
                route, route.replace("resource[", "resource\n        [")
            )
        )
        logs = self.document()["paths"]["/api/logs"]["get"]
        self.assertEqual(logs["operationId"], "getLogs")

    def test_empty_source_cannot_produce_an_empty_spec(self):
        (self.root / "src/confighttp.cpp").write_text("", encoding="utf-8")
        result = self.run_generator()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("No Web UI API routes found", result.stderr)

    def test_updated_example_is_reflected_in_schema_and_response(self):
        source = self.root / "src/confighttp.cpp"
        original = source.read_text(encoding="utf-8")
        source.write_text(
            original.replace(
                '{"status":true,"locale":"en"}', '{"locale":"fr","extra":null}'
            ),
            encoding="utf-8",
        )
        response = self.document()["paths"]["/api/configLocale"]["get"][
            "responses"
        ]["200"]
        content = response["content"]["application/json"]
        self.assertEqual(content["example"], {"locale": "fr", "extra": None})
        self.assertEqual(
            content["schema"]["properties"],
            {"locale": {"type": "string"}, "extra": {}},
        )
