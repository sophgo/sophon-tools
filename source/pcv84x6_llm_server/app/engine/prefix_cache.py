"""Prefix KV cache.

Why this exists: prefill costs ~160-200 token/s on CV84X6, so a 1900-token
prompt spends ~9.7 s before the first output token. Agent workloads resend a
long, identical system prompt every turn; caching the KV of that prefix turns
those 9.7 s into ~0.4 s.

Design notes:

* Keys are *cumulative hashes* of the token prefix, so lookup is O(L) hash
  comparisons rather than O(L^2) slice hashing.
* ``put`` stores the state at the full prompt boundary; ``lookup`` returns the
  longest cached prefix that is a prefix of the incoming prompt.
* Eviction is LRU over a byte budget. A cache that never evicts would grow
  until the NPU heap is gone, which presents as an inference failure far away
  from the cause.
"""

from __future__ import annotations

import hashlib
import logging
import os
import struct
import time
from collections.abc import Sequence as SequenceABC
from dataclasses import dataclass
from typing import Sequence

from .base import Token

logger = logging.getLogger(__name__)


@dataclass
class CacheEntry:
    length: int
    snapshot: object
    last_used: float
    nbytes: int = 0
    hits: int = 0


@dataclass
class CacheStats:
    lookups: int = 0
    hits: int = 0
    tokens_reused: int = 0
    tokens_prompted: int = 0
    evictions: int = 0
    expirations: int = 0

    @property
    def hit_rate(self) -> float:
        """Fraction of prompt tokens served from cache.

        Token-weighted rather than request-weighted on purpose: it is the number
        that actually predicts how much prefill time was saved.
        """
        total = self.tokens_reused + self.tokens_prompted
        return (self.tokens_reused / total) if total else 0.0


_SEED = b"\x00" * 32
_CHECKPOINT_STRIDE = 256
_GIB = 1024 * 1024 * 1024
_MIB = 1024 * 1024


def _pack_tokens(tokens: Sequence[Token]) -> bytes:
    """Pack token IDs as little-endian signed 32-bit ints in C (~2.3 ms for 40K on A55)."""
    n = len(tokens)
    if not n:
        return b""
    try:
        return struct.pack(f"<{n}i", *tokens)
    except (struct.error, TypeError):
        return b"".join(int(t).to_bytes(4, "little", signed=True) for t in tokens)


def _hash_tokens(tokens: Sequence[Token]) -> bytes:
    """Canonical SHA-256 digest of ``tokens`` (equals ``cumulative_hashes(tokens)[len(tokens)]``)."""
    if not tokens:
        return _SEED
    return hashlib.sha256(_pack_tokens(tokens)).digest()


class CumulativeHashes(SequenceABC):
    """Prefix-stable SHA-256 hashes of ``tokens[:i]`` using 256-token streaming checkpoints.

    Construction runs a single C-level ``struct.pack`` + one streaming SHA-256 pass
    (~3.5 ms at 40K tokens on Cortex-A55 vs ~175 ms for per-token Python hashing),
    while preserving full ``Sequence[bytes]`` semantics: O(1) length, prefix stability
    (``a[:k] == b[:k]``), O(1) indexed access (<=255 tokens from nearest checkpoint),
    slicing, iteration, and equality.
    """

    __slots__ = ("_n", "_packed", "_checkpoints")

    def __init__(self, tokens: Sequence[Token]) -> None:
        self._n = len(tokens)
        self._packed = _pack_tokens(tokens)
        mv = memoryview(self._packed)
        h = hashlib.sha256()
        checkpoints = [h.copy()]
        stride_bytes = _CHECKPOINT_STRIDE * 4
        total_bytes = self._n * 4
        for off in range(0, total_bytes, stride_bytes):
            end = min(off + stride_bytes, total_bytes)
            h.update(mv[off:end])
            if end - off == stride_bytes:
                checkpoints.append(h.copy())
        self._checkpoints = checkpoints

    def __len__(self) -> int:
        return self._n + 1

    def _digest_at(self, idx: int) -> bytes:
        if idx == 0:
            return _SEED
        blk = idx // _CHECKPOINT_STRIDE
        rem = idx - blk * _CHECKPOINT_STRIDE
        h = self._checkpoints[blk].copy()
        if rem:
            base = blk * _CHECKPOINT_STRIDE * 4
            h.update(memoryview(self._packed)[base : base + rem * 4])
        return h.digest()

    def __getitem__(self, index):
        total = self._n + 1
        if isinstance(index, slice):
            start, stop, step = index.indices(total)
            if step == 1 and stop > start:
                out: list[bytes] = []
                i = start
                mv = memoryview(self._packed)
                if i == 0:
                    out.append(_SEED)
                    i = 1
                if i < stop:
                    blk = i // _CHECKPOINT_STRIDE
                    base = blk * _CHECKPOINT_STRIDE
                    h = self._checkpoints[blk].copy()
                    if i > base:
                        h.update(mv[base * 4 : i * 4])
                    out.append(h.digest())
                    for k in range(i, stop - 1):
                        h.update(mv[k * 4 : (k + 1) * 4])
                        out.append(h.digest())
                return out
            return [self._digest_at(i) for i in range(start, stop, step)]
        if index < 0:
            index += total
        if index < 0 or index >= total:
            raise IndexError("cumulative hash index out of range")
        return self._digest_at(index)

    def __iter__(self):
        yield _SEED
        if self._n == 0:
            return
        mv = memoryview(self._packed)
        h = hashlib.sha256()
        for off in range(0, self._n * 4, 4):
            h.update(mv[off : off + 4])
            yield h.digest()

    def __eq__(self, other: object) -> bool:
        if isinstance(other, CumulativeHashes):
            return self._packed == other._packed
        if isinstance(other, list):
            return len(other) == len(self) and list(self) == other
        return NotImplemented


def cumulative_hashes(tokens: Sequence[Token]) -> CumulativeHashes:
    """h[i] = hash of tokens[:i]. h[0] is the empty prefix."""
    return CumulativeHashes(tokens)


def default_max_bytes(avail_bytes: int | None = None) -> int:
    """Size the host-RAM prefix cache from available Linux memory.

    Respects explicit ``CV84X6_PREFIX_CACHE_MAX_MB`` override when set.
    Otherwise uses adaptive RAM tiers so small-memory boards (2.5-4 GiB Linux RAM)
    stay conservative while 32 GB / 64 GB CV84X6 boards unlock multi-GiB caching
    capable of holding 32K-40K QSA snapshots (~750-930 MiB each):

    * ``avail < 6 GiB``:   ``min(512 MiB, avail // 8)``  (legacy safe tier)
    * ``6..16 GiB``:       ``min(2 GiB, avail // 4)``    (32 GB board tier)
    * ``avail >= 16 GiB``: ``min(6 GiB, avail // 4)``    (64 GB board tier)
    """
    env_mb = os.getenv("CV84X6_PREFIX_CACHE_MAX_MB")
    if env_mb is not None and env_mb.strip() != "":
        try:
            mb = int(env_mb.strip())
            if mb >= 0:
                return mb * _MIB
        except ValueError:
            pass

    avail = avail_bytes
    if avail is None:
        try:
            with open("/proc/meminfo") as f:
                for line in f:
                    if line.startswith("MemAvailable:"):
                        avail = int(line.split()[1]) * 1024
                        break
        except (OSError, ValueError, IndexError):
            avail = None
    if avail is None:
        return 64 * _MIB
    avail = max(0, int(avail))
    if avail >= 16 * _GIB:
        return min(6 * _GIB, avail // 4)
    if avail >= 6 * _GIB:
        return min(2 * _GIB, avail // 4)
    return min(512 * _MIB, avail // 8)


class PrefixCache:
    def __init__(self, max_entries: int = 32, max_bytes: int | None = None,
                 store=None, ttl_s: float = 0.0) -> None:
        self.max_entries = max_entries
        # Entries unused for longer than this are dropped (0 = never): a
        # snapshot pins NPU memory, so one nobody has reused for hours is cost
        # without benefit.
        self.ttl_s = ttl_s
        # When the snapshots live in NPU memory the host-RAM heuristic is the
        # wrong budget entirely, so take it from the store that owns them.
        #
        # That store figure is a *placement* budget, not the enforced ceiling:
        # the worker replaces ``max_bytes`` with the model's runtime budget as
        # soon as it has one (``worker.configure`` / ``apply_mem_limit``, MYS-2785).
        # Until then it only has to be generous enough not to refuse a snapshot
        # the scheduler will authorise anyway.
        if max_bytes is None and store is not None:
            max_bytes = store.budget
        self.max_bytes = default_max_bytes() if max_bytes is None else max_bytes
        self.store = store
        self._by_hash: dict[bytes, CacheEntry] = {}
        self._lengths: dict[int, int] = {}
        self._bytes = 0
        self.stats = CacheStats()

    # -- accounting -----------------------------------------------------
    def _entry_bytes(self, entry: CacheEntry) -> int:
        # Prefer the store's real measurement; fall back to a token-length
        # estimate only for stores that cannot report it.
        if entry.nbytes:
            return entry.nbytes
        return entry.length * 4096

    def _inc_length(self, length: int) -> None:
        self._lengths[length] = self._lengths.get(length, 0) + 1

    def _dec_length(self, length: int) -> None:
        n = self._lengths.get(length, 0)
        if n <= 1:
            self._lengths.pop(length, None)
        else:
            self._lengths[length] = n - 1

    def _pop_entry(self, key: bytes) -> CacheEntry:
        entry = self._by_hash.pop(key)
        self._dec_length(entry.length)
        self._bytes -= self._entry_bytes(entry)
        return entry

    def __len__(self) -> int:
        return len(self._by_hash)

    @property
    def nbytes(self) -> int:
        return self._bytes

    # -- core -----------------------------------------------------------
    def set_limits(self, max_entries: int | None = None, max_bytes: int | None = None,
                   ttl_s: float | None = None) -> None:
        """Change limits at runtime (console settings); evicts to fit at once."""
        if max_entries is not None:
            self.max_entries = max(1, int(max_entries))
        if max_bytes is not None:
            self.max_bytes = max(0, int(max_bytes))
        if ttl_s is not None:
            self.ttl_s = max(0.0, float(ttl_s))
        self.expire()
        self._evict()

    def expire(self, now: float | None = None) -> int:
        """Drop entries idle for longer than ttl_s. Returns how many."""
        if not self.ttl_s:
            return 0
        now = time.time() if now is None else now
        stale = [k for k, e in self._by_hash.items() if now - e.last_used > self.ttl_s]
        for k in stale:
            entry = self._pop_entry(k)
            self._release(entry)
            self.stats.expirations += 1
        if stale:
            logger.info("prefix cache expired %d idle entries (ttl %.0f s)", len(stale), self.ttl_s)
        return len(stale)

    def lookup(self, tokens: Sequence[Token]) -> tuple[int, object] | None:
        """Return ``(prefix_len, snapshot)`` for the longest cached prefix."""
        self.expire()
        self.stats.lookups += 1
        n = len(tokens)
        if n < 2 or not self._lengths:
            return None
        cand_lens = sorted(L for L in self._lengths if 2 <= L <= n)
        if not cand_lens:
            return None
        # Single C pack + single streaming SHA-256 pass over the sorted cached lengths
        # (~3.4 ms at 40K tokens on Cortex-A55 vs ~175 ms per-token hashing).
        max_len = cand_lens[-1]
        packed = _pack_tokens(tokens[:max_len] if max_len < n else tokens)
        mv = memoryview(packed)
        h = hashlib.sha256()
        prev = 0
        digests: list[tuple[int, bytes]] = []
        for L in cand_lens:
            h.update(mv[prev * 4 : L * 4])
            prev = L
            digests.append((L, h.copy().digest()))
        # Walk longest-first so the first match is the best match.
        for i, digest in reversed(digests):
            entry = self._by_hash.get(digest)
            if entry is not None and entry.length == i:
                entry.last_used = time.time()
                entry.hits += 1
                self.stats.hits += 1
                self.stats.tokens_reused += i
                return i, entry.snapshot
        return None

    def has(self, tokens: Sequence[Token]) -> bool:
        """True when exactly this prefix is cached (no stats, no LRU touch)."""
        n = len(tokens)
        if n < 2 or n not in self._lengths:
            return False
        entry = self._by_hash.get(_hash_tokens(tokens))
        return entry is not None and entry.length == n

    def record_prompt_tokens(self, n: int) -> None:
        """Tokens that had to be prefilled for real (unhidden by the cache)."""
        self.stats.tokens_prompted += n

    def put(self, tokens: Sequence[Token], snapshot: object) -> None:
        n = len(tokens)
        entry = CacheEntry(length=n, snapshot=snapshot, last_used=time.time())
        entry.nbytes = getattr(snapshot, "nbytes", 0) or n * 4096
        # A snapshot that cannot fit even alone must not evict useful prefixes,
        # including the old value for this very key.
        if n < 2 or self.max_entries <= 0 or entry.nbytes > self.max_bytes:
            self._release(entry)
            return
        key = _hash_tokens(tokens)
        if key in self._by_hash:
            # Same prefix again: refresh instead of duplicating.
            old = self._pop_entry(key)
            self._release(old)
        self._by_hash[key] = entry
        self._inc_length(n)
        self._bytes += entry.nbytes
        self._evict()

    def _evict(self) -> None:
        while self._by_hash and (
            len(self._by_hash) > self.max_entries or self._bytes > self.max_bytes
        ):
            oldest_key = min(self._by_hash, key=lambda k: self._by_hash[k].last_used)
            evicted = self._pop_entry(oldest_key)
            logger.info("prefix cache evicts %d-token entry (%d entries / %d MiB, caps %d / %d MiB)",
                        evicted.length, len(self._by_hash) + 1, (self._bytes + self._entry_bytes(evicted)) >> 20,
                        self.max_entries, self.max_bytes >> 20)
            # Hand the KV back to the store, or NPU memory leaks one slot per
            # eviction until the next model reload.
            self._release(evicted)
            self.stats.evictions += 1

    def evict_one(self, exclude: object = None) -> bool:
        """Drop the least recently used entry (never the one holding
        ``exclude``, a snapshot about to be restored). Returns False when
        there is nothing left to drop. Used when live sessions need the NPU
        memory the cache is holding."""
        keys = [k for k, e in self._by_hash.items() if e.snapshot is not exclude]
        if not keys:
            return False
        oldest_key = min(keys, key=lambda k: self._by_hash[k].last_used)
        evicted = self._pop_entry(oldest_key)
        logger.info("prefix cache gives up a %d-token entry (%d MiB) to live sessions",
                    evicted.length, self._entry_bytes(evicted) >> 20)
        self._release(evicted)
        self.stats.evictions += 1
        return True

    def _release(self, entry: CacheEntry) -> None:
        """Give the snapshot's memory back.

        Without a store (no tiered KV pool configured) the snapshot still owns
        NPU memory, so it must release itself -- otherwise every evicted entry
        leaks device memory until the model is reloaded.
        """
        snap = entry.snapshot
        released = False
        if self.store is not None:
            try:
                self.store.release(snap)
                released = True
            except Exception:
                pass
        if not released:
            try:
                rel = getattr(snap, "release", None)
                if callable(rel):
                    rel()
            except Exception:
                pass

    def clear(self) -> None:
        for entry in list(self._by_hash.values()):
            self._release(entry)
        self._by_hash.clear()
        self._lengths.clear()
        self._bytes = 0
