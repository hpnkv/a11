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

import asyncio
import contextlib
from pydantic_core import to_json
import os
import pathlib
import sys
from typing import Any, Iterator, Sequence

from absl import logging

from a11 import sql
from a11 import timing
from a11.data.serialization import get_global_serialization_registry
from a11.data.types import Chunk
from a11.nodes.async_node import AsyncNode
from a11.sdk import llm
from a11.sdk import presentation
from a11.sdk.usage import UsageUpdate, METADATA_KEY, merge_updates
from a11.status import Status, StatusCode
from a11.stores import chunk_store
from a11.stores import chunk_store_reader
from a11.stores import sqlite_chunk_store

TITLE_LIMIT = 60
_UNTITLED = "Untitled"


def _now_millis() -> int:
    return timing.now().nanoseconds_since_epoch // 1_000_000


def _from_chunk(
    chunk: Chunk,
    mimetype_patterns: str | Sequence[str] = "",
    obj_type: type | None = None,
) -> Any:
    return get_global_serialization_registry().from_chunk(
        chunk, mimetype_patterns, obj_type
    )


def default_root() -> pathlib.Path:
    if override := os.environ.get("A11_CHUNK_STORE_DIR", ""):
        return pathlib.Path(override).expanduser()
    if sys.platform == "ios":
        return (
            pathlib.Path("~/Library/Application Support").expanduser()
            / "a11"
            / "gateway"
            / "conversations"
        )
    if sys.platform == "android":
        data_root = (
            os.environ.get("A11_DATA_DIR", "")
            or os.environ.get("XDG_DATA_HOME", "")
            or "~"
        )
        return (
            pathlib.Path(data_root).expanduser()
            / "a11"
            / "gateway"
            / "conversations"
        )
    cache = os.environ.get("XDG_CACHE_HOME", "") or "~/.cache"
    return (
        pathlib.Path(cache).expanduser() / "a11" / "gateway" / "conversations"
    )


#: Best-effort human-readable text of an interaction's content. The shared
#: derivation every client uses, so a stored title matches what a reader sees.
interaction_text = presentation.plain_text


def make_title(interaction: llm.Interaction) -> str:
    """A one-line title for the conversation this interaction opens."""
    text = " ".join(interaction_text(interaction).split())
    if not text:
        return _UNTITLED
    if len(text) <= TITLE_LIMIT:
        return text
    return text[: TITLE_LIMIT - 1].rstrip() + "..."


class ConversationIndex:
    """The conversation list: a derived SQLite table beside the nodes.

    Connections are opened per call. The queries are single-row and the write
    rate is one upsert per chat turn, so there is nothing to pool, and a
    short-lived connection is the simplest thing that stays correct when the
    backend is restarted underneath it.
    """

    def __init__(self, path: pathlib.Path) -> None:
        self._path = path
        self._path.parent.mkdir(parents=True, exist_ok=True)
        with self._open() as tx:
            # Keep `project` in the schema for future scoped queries.
            tx.execute(sql.format("""
                    CREATE TABLE IF NOT EXISTS conversations (
                        id         TEXT PRIMARY KEY,
                        title      TEXT NOT NULL,
                        started_at INTEGER NOT NULL,
                        updated_at INTEGER NOT NULL,
                        project    TEXT NOT NULL DEFAULT ''
                    )
                    """))

    @contextlib.contextmanager
    def _open(self) -> Iterator[sql.Transaction]:
        # WAL so a second IDE instance reading the list never blocks the one
        # recording a turn.
        with sql.SqliteConnection(
            self._path,
            wal_mode=True,
            busy_retry_budget_seconds=5.0,
        ) as db:
            with db.transaction(mode=sql.SqliteTxMode.DEFERRED) as tx:
                yield tx

    def upsert(
        self, conversation_id: str, title: str, when_millis: int
    ) -> None:
        """Record or refresh one conversation, keeping its start time."""
        with self._open() as tx:
            tx.execute(
                sql.format(
                    """
                    INSERT INTO conversations
                        (id, title, started_at, updated_at)
                    VALUES ({}, {}, {}, {})
                        ON CONFLICT(id) DO UPDATE SET
                        title = excluded.title,
                        updated_at = excluded.updated_at
                    """,
                    conversation_id,
                    title,
                    when_millis,
                    when_millis,
                )
            )

    def list(self) -> list[dict[str, Any]]:
        """Every conversation, most recently active first."""
        with self._open() as tx:
            rows = tx.query(
                sql.format(
                    "SELECT id, title, started_at FROM conversations"
                    " ORDER BY updated_at DESC"
                )
            )
        return [
            {
                "id": row["id"],
                "title": row["title"],
                "started_at": row["started_at"],
            }
            for row in rows
        ]


class ConversationStore:
    """Append-only conversation storage: SQLite-backed nodes plus the index."""

    def __init__(self, root: pathlib.Path | None = None) -> None:
        self.root = pathlib.Path(root or default_root()).expanduser()
        self.root.mkdir(parents=True, exist_ok=True)
        self.index = ConversationIndex(self.root / "conversations.sqlite")
        self._chunk_root = str(self.root / "conversations")
        self._factory = sqlite_chunk_store.SQLiteChunkStoreFactory(
            self._chunk_root
        )
        self._locks: dict[str, asyncio.Lock] = {}

    def _lock(self, conversation_id: str) -> asyncio.Lock:
        return self._locks.setdefault(conversation_id, asyncio.Lock())

    async def record(
        self, interactions: Sequence[llm.Interaction]
    ) -> str | None:
        """Append interactions and merge annotations on already stored IDs.

        The client replays its whole history every turn, so this is handed the
        conversation from the top each time and appends by interaction id. That
        Replayed IDs retain their original content and action data. Metadata
        annotations merge by key, while usage retains its versioned updates.
        An unchanged replay adds nothing to storage.

        Returns the conversation id, or None when there was nothing to record.
        """
        if not interactions:
            return None
        conversation_id = interactions[0].id
        if not conversation_id:
            logging.warning(
                "conversation's first interaction has no id; not recorded"
            )
            return None

        async with self._lock(conversation_id):
            stored = await self.read(conversation_id)
            known = {interaction.id: interaction for interaction in stored}
            fresh = []
            for incoming in interactions:
                previous = known.get(incoming.id)
                if previous is None:
                    fresh.append(incoming)
                else:
                    metadata = {
                        **previous.backend_specific_metadata,
                        **incoming.backend_specific_metadata,
                    }
                    annotated = previous.model_copy(
                        update={"backend_specific_metadata": metadata}
                    )
                    merged = merge_updates(previous, annotated)
                    if (
                        merged.backend_specific_metadata
                        != previous.backend_specific_metadata
                    ):
                        fresh.append(merged)
            if fresh:
                node = AsyncNode.create(
                    conversation_id, chunk_store_factory=self._factory
                )
                for interaction in fresh:
                    # Await storage completion before `record` returns.
                    await (
                        await node.put(interaction, mimetype="application/json")
                    )
            first = stored[0] if stored else interactions[0]
            await asyncio.to_thread(
                self.index.upsert,
                conversation_id,
                make_title(first),
                _now_millis(),
            )
        return conversation_id

    async def read(self, conversation_id: str) -> list[llm.Interaction]:
        """Every interaction of a conversation, in order; empty if unknown.

        An unknown id is not an error: the client may hold the id of a
        conversation whose cache has been cleared.
        """
        store = sqlite_chunk_store.SQLiteChunkStore(
            conversation_id, self._chunk_root
        )
        size = await store.size()
        interactions: list[llm.Interaction] = []
        for seq in range(size):
            fragment = await store.get(seq)
            chunk = fragment.get_chunk()
            # A conversation node is never sealed with a final fragment, but be
            # tolerant of one: a null chunk is a stream terminator, not a value.
            if chunk is None or chunk.is_null():
                continue
            try:
                interactions.append(
                    _from_chunk(chunk, obj_type=llm.Interaction)
                )
            except Exception:
                logging.warning(
                    "conversation %s: undecodable fragment at seq %d",
                    conversation_id,
                    seq,
                    exc_info=True,
                )
        return list(
            {
                interaction.id: interaction for interaction in interactions
            }.values()
        )

    async def record_usage(
        self, base: Sequence[llm.Interaction], update: UsageUpdate
    ) -> None:
        """Persist a usage observation on the turn's initiating interaction."""
        if not base:
            return
        anchor = base[-1].model_copy(
            update={
                "backend_specific_metadata": {
                    **base[-1].backend_specific_metadata,
                    METADATA_KEY: to_json([update.model_dump(mode="json")]),
                }
            }
        )
        await self.record([*base[:-1], anchor])

    async def list(self) -> list[dict[str, Any]]:
        """The conversation list, newest first: ``{id, title, started_at}``."""
        return await asyncio.to_thread(self.index.list)


_STORE: ConversationStore | None = None


def get_conversation_store(path: str | pathlib.Path = "") -> ConversationStore:
    """The process-wide store, made on first use.

    One gateway process serves every client, and a conversation is identified
    the same way for all of them, so the store is global. Asking for a
    *different* root once it exists is an error rather than a second store: two
    stores over two roots would answer the same conversation id differently.
    """
    global _STORE
    root = pathlib.Path(path or default_root()).expanduser()

    if _STORE is not None:
        if path and _STORE.root != root:
            raise Status(
                code=StatusCode.ALREADY_EXISTS,
                message=(
                    "The global conversation store already exists at"
                    f" {_STORE.root}"
                ),
            ).to_exception()
        return _STORE

    _STORE = ConversationStore(root)
    return _STORE


async def read_interactions(
    store: chunk_store.ChunkStore, timeout: timing.Duration | None = None
) -> list[llm.Interaction]:
    """Every interaction on a *terminated* stream, without advancing it.

    An explicit ``offset`` gives the reader its own view, so this never touches
    the store's persistent cursor -- the one that ``AsyncNode.next()`` shares
    with every other reader of the node. Used to harvest an action's ports after
    the handler has closed them; the trailing null fragment that terminates such
    a port is a marker, not a value, so it is skipped.
    """
    reader = chunk_store_reader.ChunkStoreReader(
        store, {"offset": 0, "pop_chunks": False}
    )
    deadline = timeout or timing.infinite_duration()
    interactions: list[llm.Interaction] = []
    while (fragment := await reader.next(deadline)) is not None:
        chunk = fragment.get_chunk()
        if chunk is None or chunk.is_null():
            continue
        try:
            interactions.append(_from_chunk(chunk, obj_type=llm.Interaction))
        except Exception:
            logging.warning(
                "skipping undecodable interaction fragment", exc_info=True
            )
    return interactions
