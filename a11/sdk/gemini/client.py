# Copyright 2026 The A11 Authors
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

import hashlib
import os
from typing import Any

from google import genai
from google.genai import types as genai_types

from a11.status import Status, StatusCode


def get_gemini_client(
    api_key: str | None = None,
    *,
    base_url: str | None = None,
    api_version: str | None = None,
    vertexai: bool = False,
    project: str | None = None,
    location: str | None = None,
) -> genai.Client:
    """Return a cached Gemini API or Vertex AI client."""
    resolved_key = (
        api_key
        or os.environ.get("GEMINI_API_KEY", "")
        or os.environ.get("GOOGLE_API_KEY", "")
    )
    resolved_base_url = (
        base_url or os.environ.get("GOOGLE_GEMINI_BASE_URL", "")
    ).strip()
    resolved_project = (
        project or os.environ.get("GOOGLE_CLOUD_PROJECT", "")
    ).strip()
    resolved_location = (
        location or os.environ.get("GOOGLE_CLOUD_LOCATION", "")
    ).strip()

    if not vertexai and not resolved_key:
        raise Status(
            code=StatusCode.FAILED_PRECONDITION,
            message="GEMINI_API_KEY is not set, nor is a key supplied.",
        ).to_exception()

    if not hasattr(get_gemini_client, "_clients"):
        get_gemini_client._clients = {}

    cache_material = "\0".join(
        [
            resolved_key,
            resolved_base_url,
            api_version or "",
            "vertex" if vertexai else "dev",
            resolved_project,
            resolved_location,
        ]
    )
    cache_key = hashlib.sha256(cache_material.encode()).hexdigest()

    if cache_key not in get_gemini_client._clients:
        kwargs: dict[str, Any] = {}
        if vertexai:
            kwargs["vertexai"] = True
            if resolved_key:
                kwargs["api_key"] = resolved_key
            if resolved_project:
                kwargs["project"] = resolved_project
            if resolved_location:
                kwargs["location"] = resolved_location
        else:
            kwargs["api_key"] = resolved_key

        http_opts: dict[str, Any] = {}
        if resolved_base_url:
            http_opts["base_url"] = resolved_base_url
        if api_version:
            http_opts["api_version"] = api_version
        if http_opts:
            kwargs["http_options"] = genai_types.HttpOptions(**http_opts)

        get_gemini_client._clients[cache_key] = genai.Client(**kwargs)

    return get_gemini_client._clients[cache_key]
