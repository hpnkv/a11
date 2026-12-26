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

"""Subclass-friendly facade over the native in-memory chunk store."""

from collections.abc import Sequence

from a11 import _native, timing
from a11.data import types
from a11.status import Status
from a11.stores.chunk_store import NATIVE_STORE_ATTRIBUTE


class LocalChunkStore(_native.ChunkStore):
    """An in-memory store whose state and synchronization live in C++.

    The small forwarding layer keeps Python overrides virtual when a subclass is
    passed back into native readers, writers, nodes, or sessions.

    An instance of this class exposes its underlying native store directly to
    native readers and writers. Subclasses retain the forwarding layer so their
    Python overrides remain active.
    """

    # Instances are held per node; subclasses may add a dict when needed.
    __slots__ = ("_impl", "_status", NATIVE_STORE_ATTRIBUTE)

    def __init__(self, node_id: types.NameString):
        super().__init__()
        self._impl = _native.LocalChunkStore(node_id)
        self._status: Status | None = None
        if type(self) is LocalChunkStore:
            setattr(self, NATIVE_STORE_ATTRIBUTE, self._impl)

    def get(
        self,
        seq: int,
        deadline: timing.Time | None = timing.infinite_future(),
    ):
        """Wait for and return the fragment at sequence number ``seq``.

        Use a [ChunkStoreReader][a11.stores.chunk_store_reader.ChunkStoreReader]
        for ordinary sequential reads; direct lookup is useful for
        replay, inspection, and custom retention logic.
        """
        return self._impl._fast_get(seq, deadline)

    def get_by_arrival_order(
        self,
        arrival_order: int,
        deadline: timing.Time | None = timing.infinite_future(),
    ):
        """Wait for a fragment by its zero-based ingestion order.

        Arrival order can differ from sequence order when fragments reach a
        store out of order.
        """
        return self._impl._fast_get_by_arrival_order(arrival_order, deadline)

    def next(
        self,
        deadline: timing.Time | None = timing.infinite_future(),
        limit: int = 1,
    ):
        """Read from the store's shared logical-sequence cursor.

        The cursor advances through sequence numbers 0, 1, 2, and so on,
        waiting at gaps. ``None`` is the clean end sentinel, not a placeholder
        for a missing fragment. Use `get_by_arrival_order` for ingestion order;
        most agent code should let ``ChunkStoreReader`` manage this cursor,
        buffering, ordering, and end-of-stream handling.
        """
        return self._impl._fast_next(deadline, limit)

    def put(self, fragment: types.NodeFragment):
        """Append one fragment and return its accepted sequence number."""
        return self._impl._fast_put(fragment)

    def put_many(
        self, fragments: Sequence[types.NodeFragment]
    ):
        """Append a batch and return sequence numbers in matching order."""
        return self._impl._fast_put_many(
            fragments if type(fragments) is list else list(fragments)
        )

    def clear_data(self, seq: int):
        """Discard one stored payload while retaining its sequence slot.

        This supports ``pop_chunks`` readers and retention policies without
        changing the ordering metadata seen by other readers.
        """
        return self._impl._fast_clear_data(seq)

    def get_seq_for_arrival_order(self, arrival_order: int):
        """Translate a zero-based ingestion position to its sequence number."""
        return self._impl._fast_get_seq_for_arrival_order(arrival_order)

    def get_final_seq(self):
        """Return the logical final sequence, if a final fragment was written.

        Finality and closure are independent: closing writes does not create a
        final sequence, and writing a final fragment does not close the store.
        """
        return self._impl._fast_get_final_seq()

    def get_write_status(self):
        """Observe write closure without consuming fragments."""
        return self._impl._fast_get_write_status()

    async def close_writes_with_status(
        self,
        status: Status,
        return_status_if_already_closed: bool = False,
    ) -> Status:
        """Seal writes with ``status`` and wake blocked readers.

        This records whether production completed or failed, but it does not
        mark any fragment as the final data value. Producers that need semantic
        finality should write a fragment with ``continued=False`` first (most
        commonly through ``AsyncNode.finalize``, which does both).
        """
        returned = await self._impl.close_writes_with_status(
            status, return_status_if_already_closed
        )
        self._status = returned
        return returned

    def size(self):
        """Return the number of fragment slots currently held in memory."""
        return self._impl._fast_size()

    def get_id(self) -> types.NameString:
        """Return the node id whose fragment log this store backs."""
        return self._impl.get_id()

    def get_impl(self) -> _native.LocalChunkStore:
        """Return the owned native implementation."""

        return self._impl


__all__ = ["LocalChunkStore"]
