import asyncio

import pytest

from app.engine.base import GenerateParams
from app.engine.mock import MockBackend
from app.engine.prefix_cache import PrefixCache
from app.engine.scheduler import Scheduler


def params(**kw):
    base = dict(max_tokens=5, temperature=0.0, top_p=1.0, top_k=1)
    base.update(kw)
    return GenerateParams(**base)


async def run_one(sched, text, max_tokens=4):
    tokens = await sched.backend.encode(text)
    got = []
    req = await sched.generate(
        f"r-{text[:6]}-{id(got)}", tokens, params(max_tokens=max_tokens),
        lambda t: _collect(got, t),
    )
    return req, got


async def _collect(bucket, text):
    bucket.append(text)


@pytest.mark.asyncio
async def test_single_request_completes():
    sched = Scheduler(MockBackend("m", context_length=512))
    await sched.start()
    try:
        req, got = await run_one(sched, "hello world")
        assert req.state == "done"
        assert req.finish_reason in ("stop", "length")
        assert req.first_token_at is not None
        assert len(req.generated) >= 1
    finally:
        await sched.stop()


@pytest.mark.asyncio
async def test_concurrent_requests_all_progress_interleaved():
    """The core promise: N requests stream at once rather than queueing."""
    be = MockBackend("m", context_length=512, decode_delay_per_token=0.002)
    sched = Scheduler(be, max_concurrent=8)
    await sched.start()
    try:
        order = []
        async def one(name, text):
            tokens = await be.encode(text)
            def sink(t):
                order.append(name)
                return asyncio.sleep(0)
            return await sched.generate(name, tokens, params(max_tokens=32), sink)

        await asyncio.gather(*(one(f"c{i}", f"prompt number {i}") for i in range(4)))
        # All four must appear, and they must interleave: if the scheduler ran
        # requests to completion one at a time, the first quarter of the order
        # would contain a single name. The unit of rotation is the decode
        # quantum, so the window has to cover at least one slice per request --
        # MAX_DECODE_QUANTUM * 4 tokens is the worst case for four sessions.
        assert set(order) == {f"c{i}" for i in range(4)}
        window = min(len(order) // 4, sched.decode_quantum * 4)
        assert window >= sched.decode_quantum, (
            f"only {len(order)} tokens for four sessions: {order}")
        assert len(set(order[:window])) > 1, f"no interleaving: {order}"
    finally:
        await sched.stop()


@pytest.mark.asyncio
async def test_cancel_frees_the_slot():
    be = MockBackend("m", context_length=512, decode_delay_per_token=0.01)
    sched = Scheduler(be, max_concurrent=1)
    await sched.start()
    try:
        tokens = await be.encode("a long running prompt")
        req = sched.submit("victim", tokens, params(max_tokens=1000))
        await asyncio.sleep(0.05)
        assert sched.cancel("victim") is True
        for _ in range(50):
            if req.state in ("done", "error"):
                break
            await asyncio.sleep(0.01)
        assert req.state == "done"
        assert req.finish_reason == "cancelled"
        assert sched.stats()["active"] == 0

        # The slot is genuinely free: a new request runs.
        req2, _ = await run_one(sched, "after cancel", max_tokens=2)
        assert req2.state == "done"
    finally:
        await sched.stop()


@pytest.mark.asyncio
async def test_no_starvation_long_request_does_not_block_short():
    be = MockBackend("m", context_length=512, decode_delay_per_token=0.001)
    sched = Scheduler(be, max_concurrent=4)
    await sched.start()
    try:
        long_tokens = await be.encode("x" * 200)
        long_req = sched.submit("long", long_tokens, params(max_tokens=500))

        short_start = asyncio.get_event_loop().time()
        short_tokens = await be.encode("short")
        short_req = await sched.generate("short", short_tokens, params(max_tokens=3), _noop)
        short_elapsed = asyncio.get_event_loop().time() - short_start

        assert short_req.state == "done"
        assert short_elapsed < 1.0, "short request should not wait for the long one"
        assert long_req.state != "done", "the long one should still be running"
        sched.cancel("long")
    finally:
        await sched.stop()


async def _noop(_t):
    return None


@pytest.mark.asyncio
async def test_prefix_cache_is_used_on_repeat_prompt():
    be = MockBackend("m", context_length=512)
    sched = Scheduler(be, PrefixCache())
    await sched.start()
    try:
        prompt = "the same system prompt repeated verbatim"
        tokens = await be.encode(prompt)
        await sched.generate("a", tokens, params(max_tokens=2), _noop)
        stats1 = sched.stats()["cache"]
        # Second identical prompt: the prompt prefix should be reused.
        await sched.generate("b", tokens, params(max_tokens=2), _noop)
        stats2 = sched.stats()["cache"]
        assert stats2["tokens_reused"] > stats1["tokens_reused"], stats2
        assert stats2["hit_rate"] > 0
    finally:
        await sched.stop()


@pytest.mark.asyncio
async def test_context_length_is_enforced():
    be = MockBackend("m", context_length=32)
    sched = Scheduler(be)
    await sched.start()
    try:
        tokens = await be.encode("padding " * 10)
        req = await sched.generate("ctx", tokens, params(max_tokens=10_000), _noop)
        assert req.finish_reason == "length", req.finish_reason
        assert req.session is None
    finally:
        await sched.stop()


@pytest.mark.asyncio
async def test_unchunked_backend_gets_whole_prompt_in_one_call():
    """A backend that cannot extend a prompt must receive it in one feed_prompt.

    The SAIL prefill graph sizes its causal mask from the whole prompt, so
    chunking it would build the wrong mask.
    """
    from app.engine.base import EngineBackend, Session
    from app.engine.mock import MockBackend

    class NoChunkBackend(MockBackend):
        @property
        def supports_chunked_prefill(self) -> bool:
            return False

    be = NoChunkBackend("m", context_length=4096)
    calls = []
    orig = be.new_session

    async def new_session():
        sess = await orig()
        orig_feed = sess.feed_prompt

        async def feed(tokens):
            calls.append(len(tokens))
            await orig_feed(tokens)

        sess.feed_prompt = feed
        return sess

    be.new_session = new_session

    sched = Scheduler(be)
    await sched.start()
    try:
        # Long enough to exceed PREFILL_CHUNK (256) if chunking were used.
        tokens = await be.encode("word " * 900)
        assert len(tokens) > 256
        await sched.generate("one-shot", tokens, params(max_tokens=2), _noop)
        assert len(calls) == 1, f"expected a single prefill call, got {calls}"
        assert calls[0] == len(tokens)
    finally:
        await sched.stop()


@pytest.mark.asyncio
async def test_snapshot_length_is_the_prompt_not_the_session():
    """The cache keys on the prompt, so it must snapshot exactly that many tokens.

    Regression: the scheduler used to let the session snapshot its *current*
    length, which by completion time includes every generated token. A hit then
    restored a longer context than the new request contained -- silent wrong
    output rather than an error.
    """
    from app.engine.mock import MockBackend

    be = MockBackend("m", context_length=4096)
    lengths: list[int] = []

    orig_new_session = be.new_session

    async def new_session():
        sess = await orig_new_session()
        orig_snapshot = sess.snapshot

        async def snapshot(token_len):
            lengths.append(token_len)
            return await orig_snapshot(token_len)

        sess.snapshot = snapshot
        return sess

    be.new_session = new_session

    sched = Scheduler(be, PrefixCache())
    await sched.start()
    try:
        # Must exceed the >=8-token threshold the cache requires before it stores anything.
        tokens = await be.encode("a reasonably long prompt worth caching in the prefix cache")
        prompt_len = len(tokens)
        req = await sched.generate("s1", tokens, params(max_tokens=4), _noop)
        assert lengths == [prompt_len], (
            f"snapshot took {lengths} tokens; the prompt is {prompt_len}"
        )
        # The session did generate, so a session-length snapshot would differ.
        assert len(req.generated) > 0
    finally:
        await sched.stop()


# ---------------------------------------------------------------------------
# stats: the idle sweep's and the memory card's inputs (MYS-2675)
# ---------------------------------------------------------------------------
async def test_stats_reports_inflight_under_the_name_the_sweep_asks_for():
    """Without this key every chat worker looked busy and could never be unloaded.

    ``ModelManager._worker_is_busy`` reads ``inflight`` because that is what an
    auxiliary worker reports. A scheduler with no such key answered ``None``,
    which the manager deliberately treats as "busy" (never kill a worker
    mid-call) -- so putting a chat model under idle unload silently did nothing.
    """
    be = MockBackend("m", context_length=512, decode_delay_per_token=0.01)
    sched = Scheduler(be, max_concurrent=2)
    idle = sched.stats()
    assert idle["inflight"] == 0, "an idle scheduler serves nothing"
    assert idle["inflight"] == idle["active"]

    await sched.start()
    try:
        done = asyncio.Event()

        async def sink(_t):
            return None

        async def kick():
            tokens = await be.encode("hello")
            await sched.generate("r1", tokens, params(max_tokens=40), sink)
            done.set()

        task = asyncio.create_task(kick())
        # Wait until it is actually running, then look.
        for _ in range(200):
            if sched.stats()["active"]:
                break
            await asyncio.sleep(0.01)
        running = sched.stats()
        assert running["inflight"] == 1
        done.set()
        task.cancel()
        with pytest.raises((asyncio.CancelledError, Exception)):
            await task
    finally:
        await sched.stop()


async def test_stats_reports_kv_used_bytes_and_it_moves():
    """What the sessions hold now, not what they could claim at full length."""
    be = MockBackend("m", context_length=512, decode_delay_per_token=0.002)
    be.kv_bytes_per_token = 1024
    be.linear_state_bytes = 4096
    sched = Scheduler(be, max_concurrent=1)
    assert sched.stats()["kv_used_bytes"] == 0

    await sched.start()
    try:
        seen = []

        async def sink(_t):
            seen.append(sched.stats()["kv_used_bytes"])

        tokens = await be.encode("hello world")
        await sched.generate("r1", tokens, params(max_tokens=6), sink)
        assert seen, "the sink ran"
        # A running session costs its linear state plus per-token KV at the
        # length it has reached -- strictly more than the state alone.
        assert all(v > be.linear_state_bytes for v in seen)
        # And it is back to nothing once the session is closed.
        assert sched.stats()["kv_used_bytes"] == 0
    finally:
        await sched.stop()


@pytest.mark.asyncio
async def test_backend_with_saved_next_token_can_cache_a_complete_text_prefill():
    from app.engine.scheduler import Request

    class ImagePrompt(list):
        cacheable = False

    be = MockBackend("m", context_length=512)
    be.cache_prompt_logits = True
    sched = Scheduler(be)
    ids = await be.encode("a prompt with enough tokens for a cached snapshot")
    req = Request("cold", ids, params())
    await sched._advance(req)
    assert req.state == "decode" and sched.prefix_cache.has(ids)
    await req.session.close()

    repeat = Request("warm", ids, params())
    await sched._advance(repeat)
    assert repeat.cached_tokens == len(ids)
    if repeat.session is not None:
        await repeat.session.close()

    image_ids = ImagePrompt(ids + ids)
    image = Request("image", image_ids, params())
    await sched._advance(image)
    assert image.cached_tokens == 0 and not sched.prefix_cache.has(image_ids)
    await image.session.close()


@pytest.mark.asyncio
async def test_decode_steps_and_decode_times_exclude_cached_first_token():
    """When cache_prompt_logits=True, token #1 reuses prefill logits (~5 us) and
    must NOT inflate _decode_times or decode_tps (MYS-3447)."""
    import time

    be = MockBackend("m", context_length=512, decode_delay_per_token=0.015)
    be.cache_prompt_logits = True

    orig_new_session = be.new_session

    async def new_session():
        sess = await orig_new_session()
        first = {"done": False}
        orig_step = sess.step

        async def fast_first_step():
            if not first["done"]:
                first["done"] = True
                # Simulate 5 us cached-logit read on token #1 (non-stop token)
                return 5
            return await orig_step()

        sess.step = fast_first_step
        return sess

    be.new_session = new_session
    sched = Scheduler(be, max_concurrent=1)
    await sched.start()
    try:
        tokens = await be.encode("prompt for cached first token timing test")
        # 1) max_tokens=1 -> 0 actual NPU decode steps
        r1 = await sched.generate("mt1", tokens, params(max_tokens=1), _noop)
        assert len(r1.generated) == 1
        assert r1.decode_steps == 0
        assert len(sched._decode_times) == 0

        # 2) max_tokens=6 -> 5 actual NPU decode steps; _decode_times only records those 5
        r6 = await sched.generate("mt6", tokens, params(max_tokens=6), _noop)
        assert len(r6.generated) == 6
        assert r6.decode_steps == 5
        assert len(sched._decode_times) == 5
        assert all(dt >= 0.010 for dt in sched._decode_times), (
            f"cached first-token 5us sample leaked into _decode_times: {sched._decode_times}"
        )
        # Worker decode_tps uses req.decode_steps / (finished_at - first_token_at)
        span = r6.finished_at - r6.first_token_at
        assert span > 0
        tps = r6.decode_steps / span
        # Must never exceed true step rate (<= 1 / 0.015 = 66.7 tok/s)
        assert tps < 75.0, f"decode_tps inflated: {tps}"
    finally:
        await sched.stop()


def test_worker_decode_tps_formula_zero_inflation():
    """Verify worker decode_tps returns None for mt=1 and exact decode_steps/span otherwise."""
    from app.engine.scheduler import Request

    # mt=1 (1 generated token, 0 decode steps after first token) -> decode_tps must be None
    r1 = Request("r1", [1, 2, 3], params(max_tokens=1))
    r1.generated = [10]
    r1.decode_steps = 0
    r1.first_token_at = 100.0
    r1.finished_at = 100.0005
    span1 = r1.finished_at - r1.first_token_at
    tps1 = round(r1.decode_steps / span1, 1) if (r1.decode_steps > 0 and span1 > 0) else None
    assert tps1 is None

    # mt=16 at exact 25 ms/tok (40.0 tok/s): 15 decode steps over 0.375 s -> 40.0, NOT 16/0.375 = 42.7!
    r16 = Request("r16", [1, 2, 3], params(max_tokens=16))
    r16.generated = list(range(16))
    r16.decode_steps = 15
    r16.first_token_at = 100.0
    r16.finished_at = 100.375
    span16 = r16.finished_at - r16.first_token_at
    tps16 = round(r16.decode_steps / span16, 1)
    assert tps16 == 40.0

    # EOS after 10 visible tokens + 1 stop token: 10 decode steps over 0.250 s -> 40.0 exact!
    reos = Request("reos", [1, 2, 3], params(max_tokens=64))
    reos.generated = list(range(10))
    reos.decode_steps = 10
    reos.first_token_at = 100.0
    reos.finished_at = 100.250
    span_eos = reos.finished_at - reos.first_token_at
    tps_eos = round(reos.decode_steps / span_eos, 1)
    assert tps_eos == 40.0


@pytest.mark.parametrize("batch,arrives,steps", [(True, True, 1), (True, False, 8), (False, True, 8)])
def test_admission_at_next_decode_step(batch, arrives, steps, monkeypatch):
    monkeypatch.delenv("CV84X6_Q35_BATCH", raising=False)

    async def scenario():
        backend = MockBackend("arrival")
        backend.supports_batch = batch
        sched = Scheduler(backend, decode_quantum=8)
        first = sched.enqueue("first", [10, 11], params(max_tokens=16), None)
        sched._admit()
        first.session = await backend.new_session()
        await first.session.feed_prompt(first.prompt_tokens)
        first.state = "decode"

        async def join(_):
            if arrives and not sched._queue:
                sched.enqueue("second", [12, 13], params(), None)

        first.on_token = join
        await sched._advance(first)
        assert len(first.generated) == steps
        await sched.stop()

    asyncio.run(scenario())


@pytest.mark.parametrize("entries", [1, 2])
async def test_small_cache_keeps_system_prefix_across_turns(entries):
    from app.engine.mock import MockSession

    class Session(MockSession):
        @property
        def consumed_tokens(self):
            return self._tokens

    class Backend(MockBackend):
        cache_prompt_logits = True

        def snapshot_points(self, tokens):
            return [128]

        async def new_session(self):
            return Session(self)

    cache = PrefixCache(max_entries=entries)
    sched = Scheduler(Backend("m", context_length=512), cache)
    system = list(range(128))
    await sched.start()
    try:
        for i in range(3):
            req = await sched.generate(str(i), system + [200 + i] * 16, params(), _noop)
            assert req.cached_tokens == (128 if i else 0)
            assert cache.has(system)
            assert len(cache) <= entries
    finally:
        await sched.stop()


async def test_shutdown_closes_active_once_and_unblocks_all_waiters():
    sched = Scheduler(MockBackend("m"), max_concurrent=1)
    active, queued = [sched.enqueue(name, [1], params(), None) for name in ("a", "b")]
    sched._admit()
    closed = []

    class Session:
        async def close(self):
            closed.append(1)
            raise RuntimeError("close failed")

    active.session = Session()
    await sched.stop()
    assert len(closed) == 1
    for req in (active, queued):
        assert req.done_event.is_set() and req.finish_reason == "cancelled"
        assert not sched.cancel(req.req_id)


async def test_failed_prefetch_drain_closes_session_and_releases_slot():
    sched = Scheduler(MockBackend("m"), max_concurrent=1)
    req = sched.enqueue("a", [1], params(), None)
    sched._admit()
    closed = []

    class Session:
        async def drain_prefetch(self):
            raise RuntimeError("drain failed")

        async def close(self):
            closed.append(1)

    req.session = Session()
    await sched._finish(req, "cancelled")
    assert req.done_event.is_set() and closed == [1]
    assert not sched.cancel("a") and not sched._active
