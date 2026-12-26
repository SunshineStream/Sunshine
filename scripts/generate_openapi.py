"""Generate the OpenAPI document from routes and Doxygen examples."""

import json
import os
import re
import tomllib
from dataclasses import dataclass
from pathlib import Path
from urllib.parse import SplitResult, parse_qsl, urlsplit

ROOT = Path(__file__).resolve().parents[1]
INDEX_PATTERN = "([0-9]+)"
INDEX_PARAMETER = "{index}"
BASIC = {"basicAuth": []}


@dataclass(frozen=True)
class HandlerDocs:
    """Values shared by the reference page and the OpenAPI operation."""

    summary: str
    method: str
    url: SplitResult
    body: dict | None
    response: dict | None


def registered_routes(source):
    """Read anchored API routes and reject unsupported patterns."""
    routes = {}
    for statement in re.findall(
        r"^[ \t]*server\.resource([^;]*);", source, re.MULTILINE
    ):
        if "/api/" not in statement:
            continue
        match = re.fullmatch(
            r'\[web_ui_route\("\^(/api/[^"]+)\$"\)\]'
            r'\s*\["([A-Z]+)"\]\s*=\s*(\w+)',
            statement.strip(),
        )
        if not match:
            raise ValueError(f"Unsupported API registration: {statement}")
        pattern, method, handler = match.groups()
        path = pattern.replace(INDEX_PATTERN, INDEX_PARAMETER)
        if not re.fullmatch(
            r"/api/[\w/-]+(?:/\{index\})?", path
        ) or method not in {"GET", "POST", "DELETE"}:
            raise ValueError(f"Unsupported API path: {pattern}")
        if (method, path) in routes:
            raise ValueError(f"Duplicate route: {method} {path}")
        routes[method, path] = handler
    if not routes:
        raise ValueError("No Web UI API routes found")
    return routes


def handler_docs(source):
    """Pair each Doxygen example with its own function."""
    docs = {}
    for block in source.split("/**")[1:]:
        comment, _, declaration = block.partition("*/")
        if "@api_examples" not in comment:
            continue
        function = re.match(r"\s*void\s+(\w+)\s*\(", declaration)
        brief = re.search(r"@brief (.+)", comment)
        example = re.search(r"@api_examples\{(.+)\}", comment)
        if not (function and brief and example):
            raise ValueError(
                "Invalid API documentation before "
                f"{declaration.strip().splitlines()[:1]}"
            )
        endpoint, method, body = (
            part.strip() for part in example[1].split("|:|", 2)
        )
        response = re.search(r"@par Example response\s*\* `(.+)`", comment)
        docs[function[1]] = HandlerDocs(
            brief[1],
            method,
            urlsplit(endpoint),
            json.loads(body),
            json.loads(response[1]) if response else None,
        )
    return docs


def parameters(path, method, query):
    """Describe URL parameters separately from request bodies."""
    result = []
    if INDEX_PARAMETER in path:
        result.append(
            {
                "name": "index",
                "in": "path",
                "required": True,
                "description": (
                    "Zero-based index in the current application list."
                ),
                "schema": {"type": "integer", "minimum": 0},
            }
        )
    for name, value in parse_qsl(query, keep_blank_values=True):
        result.append(
            {
                "name": name,
                "in": "query",
                "schema": {"type": "string"},
                "example": value,
            }
        )
    if method in {"POST", "DELETE"}:
        result.append({"$ref": "#/components/parameters/csrfToken"})
    return result


def example_schema(value):
    """Infer field types while allowing omitted and extra fields."""
    if isinstance(value, dict):
        return {
            "type": "object",
            "properties": {k: example_schema(v) for k, v in value.items()},
        }
    if isinstance(value, list):
        return {
            "type": "array",
            "items": example_schema(value[0]) if value else {},
        }
    if value is None:
        return {}
    return {
        "type": {
            str: "string",
            int: "integer",
            bool: "boolean",
            float: "number",
        }[type(value)]
    }


def json_body(handler, example):
    """Add alternatives that the example request omits."""
    schema = example_schema(example)
    if handler == "saveConfig":
        # Users choose their own config keys. The example is a placeholder.
        schema = {"type": "object"}
    elif handler == "updateVirtualInputLicense":
        schema["properties"]["action"]["enum"] = [
            "activate",
            "validate",
            "deactivate",
        ]
        schema["properties"]["license_key"] = {
            "type": "string",
            "writeOnly": True,
            "description": "Required for activation.",
        }
    elif handler == "uploadCover":
        schema["properties"]["data"] = {
            "type": "string",
            "contentEncoding": "base64",
            "description": "Image data when url is omitted.",
        }
    return {
        "required": True,
        "content": {
            "application/json": {"schema": schema, "example": example}
        },
    }


def responses(handler, docs):
    """Document the wire format, including non-JSON responses."""
    success = {
        "description": (
            "Request processed. Check the returned status where present."
        )
    }
    result = {"200": success}
    if handler == "restart":
        success["description"] = (
            "Restart requested. The connection may close before "
            "a response arrives."
        )
    elif handler == "getLogs":
        success["content"] = {"text/plain": {"schema": {"type": "string"}}}
    elif handler == "getCover":
        success["content"] = {"image/png": {}}
        result["404"] = {"description": "Cover image not found."}
    else:
        if docs.response is None:
            raise ValueError(f"Missing example response for {handler}")
        success["content"] = {
            "application/json": {
                "schema": example_schema(docs.response),
                "example": docs.response,
            }
        }
    if docs.method != "GET" or handler in {
        "getApps",
        "getCover",
        "browseDirectory",
    }:
        result["400"] = {"description": "Invalid request or operation failed."}
    if handler != "getLocale":
        result["401"] = {"description": "Missing or invalid credentials."}
        result["403"] = {
            "description": "Web UI access denied for this address."
        }
    return result


def operation(handler, path, docs):
    """Describe a Web UI endpoint and any authentication exceptions."""
    result = {
        "operationId": handler,
        "summary": docs.summary,
        "responses": responses(handler, docs),
    }
    if handler == "getLocale":
        result["security"] = []
    elif handler == "savePassword":
        result["security"] = [BASIC, {}]
        result["description"] = (
            "Authentication is optional only during initial setup."
        )
    params = parameters(path, docs.method, docs.url.query)
    if params:
        result["parameters"] = params
    if docs.body is not None:
        result["requestBody"] = json_body(handler, docs.body)
    return result


def api_paths(source, reference):
    """Match registrations, reference sections and examples one to one."""
    routes = registered_routes(source)
    docs = handler_docs(source)
    paths = {}
    headings = re.findall(
        r"^## (\w+) (/api/\S+)\s+@copydoc confighttp::(\w+)\(\)",
        reference,
        re.MULTILINE,
    )
    for method, path, handler in headings:
        if routes.pop((method, path), None) != handler:
            raise ValueError(
                "Reference does not match registration: "
                f"{method} {path} ({handler})"
            )
        if handler not in docs:
            raise ValueError(f"Missing @api_examples for {handler}")
        example = docs.pop(handler)
        pattern = re.escape(path).replace(re.escape(INDEX_PARAMETER), "[0-9]+")
        if method != example.method or not re.fullmatch(
            pattern, example.url.path
        ):
            raise ValueError(
                f"Wrong example for {handler}: expected {method} {path}"
            )
        paths.setdefault(path, {})[method.lower()] = operation(
            handler, path, example
        )
    if routes or docs:
        raise ValueError(
            "Missing API reference entries for "
            f"{sorted(set(routes.values()) | docs.keys())}"
        )
    return paths


def generate(source, reference, version):
    """Assemble a self-contained specification for API clients."""
    return {
        "openapi": "3.1.0",
        "info": {"title": "Sunshine Web UI API", "version": version},
        "servers": [
            {
                "url": "https://localhost:47990",
                "description": (
                    "Default Web UI. Include the configured base path "
                    "when overriding this URL."
                ),
            }
        ],
        "security": [BASIC],
        "components": {
            "securitySchemes": {
                "basicAuth": {"type": "http", "scheme": "basic"}
            },
            "parameters": {
                "csrfToken": {
                    "name": "X-CSRF-Token",
                    "in": "header",
                    "schema": {"type": "string"},
                    "description": (
                        "For cross-origin browser requests, obtain a token "
                        "from GET /api/csrf-token."
                    ),
                },
            },
        },
        "paths": api_paths(source, reference),
    }


def main():
    """Write the specification after Dockle builds the site."""
    config = tomllib.loads((ROOT / "dockle.toml").read_text(encoding="utf-8"))
    document = generate(
        (ROOT / "src/confighttp.cpp").read_text(encoding="utf-8"),
        (ROOT / "docs/api.md").read_text(encoding="utf-8"),
        os.environ.get("READTHEDOCS_VERSION") or config["project"]["version"],
    )
    output = ROOT / config["build"]["output"] / "openapi.json"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
