// Executable source-invariant tests for the decode submission/state changes
// (MYS-2377). Runs on a plain host: the linked libbmrt/libbmlib are the fakes
// in fake_bm.cpp, so every assertion below is a real observation of the engine
// binary's behaviour, not a grep over its source.
//
// What it proves, matching the acceptance criteria:
//   1. decode queues its layer launches and syncs once, before the consumer;
//   2. Session::decode() returns only after that sync -- the public contract
//      ("the token is done when the call returns") still holds;
//   3. a sync sits between the last decode layer and lm_head, and decode()
//      returns with nothing in flight;
//   4. conv_state is not copied onto itself when the graph updates in place,
//      and still is when a bmodel hands back a separate buffer;
//   5. rec_state (output 2) keeps its explicit copy;
//   6. a failed launch or sync still sets `fault` and is reported;
//   7. the prefill alignment guard is still 64 (LLM_PREFILL_ALIGN default) and
//      prefill still syncs every launch;
//   8. two interleaved sessions keep their own history, and snapshot/restore
//      into a third session continues identically;
//   9. a fresh prefill no longer memsets the FA K/V buffers (2.50 GiB on the
//      board), while a restore still clears them, and park/unpark still carries
//      a session's live KV across a resident switch (MYS-2477).
//
// Build/run: tests/native/run_tests.sh
#include "llm_engine.h"

#include "fake_bm.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool cond, const std::string& what) {
  g_checks++;
  if (!cond) {
    g_failures++;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  }
}

std::string g_model = "/dev/null";

struct Fixture {
  cv84x6::Engine eng;
  bool loaded = false;
};

// Load the fake model. `linear_inplace` = true mimics addr_mode=1 bmodels.
bool load(Fixture* f, bool linear_inplace = true) {
  fake_bm::build("q", linear_inplace);
  f->loaded = f->eng.load(g_model, 0);
  if (!f->loaded) std::fprintf(stderr, "load failed: %s\n", f->eng.last_error().c_str());
  return f->loaded;
}

// Load the fake model with a *masked* prefill graph (the Valen layout: the FA
// prefill graph takes its attention mask as a third input). Without it the
// engine refuses set_prefill_visibility outright, so every one-shot override
// test needs this fixture.
bool load_masked(Fixture* f, bool linear_inplace = true) {
  fake_bm::build("q", linear_inplace, /*hidden=*/16, /*seq=*/256,
                 /*prefill_mask=*/true);
  f->loaded = f->eng.load(g_model, 0);
  if (!f->loaded) std::fprintf(stderr, "load failed: %s\n", f->eng.last_error().c_str());
  return f->loaded;
}

// Same masked model, but with a context wider than one prefill chunk. The
// default fixture has seq=256 against max_input=512, so `min(max_input,
// seq_len-1)` collapses to the context bound and a test cannot tell which of
// the two limits a refusal came from. seq=1024 separates them: max_input=512 is
// the per-chunk bound, seq_len-1=1023 the context bound.
bool load_masked_wide(Fixture* f) {
  fake_bm::build("q", /*linear_inplace=*/true, /*hidden=*/16, /*seq=*/1024,
                 /*prefill_mask=*/true);
  f->loaded = f->eng.load(g_model, 0);
  if (!f->loaded) std::fprintf(stderr, "load failed: %s\n", f->eng.last_error().c_str());
  return f->loaded;
}

// A caller-supplied visibility matrix: `n` x `n`, row-major, non-zero =
// visible. `wide` marks every row visible to every key, which no causal mask
// can produce -- so a test can tell "the engine applied the override" from
// "the engine fell back to causal" by looking at any single lane above the
// diagonal.
std::vector<unsigned char> wide_matrix(int n) {
  return std::vector<unsigned char>(static_cast<size_t>(n) * n, 1);
}

// The default triangular structure, as a caller would hand it over: row r sees
// keys [0, r] and nothing after. Representable for any prompt length, because
// every request is for a key at or before the query's own position.
std::vector<unsigned char> causal_matrix(int n) {
  std::vector<unsigned char> m(static_cast<size_t>(n) * n, 0);
  for (int r = 0; r < n; r++)
    for (int c = 0; c <= r; c++) m[static_cast<size_t>(r) * n + c] = 1;
  return m;
}

// True when row `r` of a submitted mask is purely causal (key c visible iff
// c <= r for every c < limit, everything at or past `limit` hidden).
bool row_is_causal(const std::vector<unsigned char>& row, int r, int limit) {
  for (int c = 0; c < static_cast<int>(row.size()); c++) {
    const bool want = (c <= r && c < limit);
    if ((row[static_cast<size_t>(c)] != 0) != want) return false;
  }
  return true;
}

// True when any lane above the diagonal is visible in row `r` -- i.e. the row
// is *not* something the default causal mask could have produced.
bool row_sees_ahead(const std::vector<unsigned char>& row, int r) {
  for (int c = r + 1; c < static_cast<int>(row.size()); c++)
    if (row[static_cast<size_t>(c)]) return true;
  return false;
}

// True when `row` is the causal decode mask for KV slot `cur_pos`: keys
// [0, cur_pos) visible, [cur_pos, win] hidden. The last lane (the one past the
// window) is left visible by the engine and is not part of the question, so it
// is exempt -- what matters is that no key *after* cur_pos inside the window is
// visible, which is what a leaked bidirectional row would do.
bool row_is_decode_causal(const std::vector<unsigned char>& row, int cur_pos) {
  const int win = static_cast<int>(row.size()) - 1;  // last lane is outside
  for (int c = 0; c < win; c++)
    if ((row[static_cast<size_t>(c)] != 0) != (c < cur_pos)) return false;
  return true;
}

// Drive one token through a session, returning the token id.
int step(cv84x6::Session* s) { return s->decode(); }

// prefill() samples the first token; the next decode() only hands it back
// without touching the NPU. Tests that measure decode work call this first.
bool prefill_ready(cv84x6::Session* s, const int* ids, int n) {
  if (!s->prefill(ids, n, nullptr, nullptr, 0)) return false;
  return s->decode() >= 0;
}

// --- 1/2/3: submission depth and the boundary before the consumer -----------
void test_decode_submits_layers_then_syncs_once() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  auto s = f.eng.new_session();
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  check(prefill_ready(s.get(), prompt, 8), "prefill succeeds");

  fake_bm::reset();
  const int tok = step(s.get());
  check(tok >= 0, "decode returns a token");

  // Prefill sampled the first token, so one decode() is one full layer sweep.
  const int layers = f.eng.num_layers();
  check(fake_bm::launches_of("embedding_cache") == 1, "decode launches the embedding graph once");
  int block_launches = 0;
  for (int i = 0; i < layers; i++)
    block_launches += fake_bm::launches_of("block_cache_" + std::to_string(i));
  check(block_launches == layers,
        "every decode layer launched once, got " + std::to_string(block_launches));

  // The whole point: layers go out back to back instead of one sync each.
  const int run = fake_bm::longest_unsynced_run();
  check(run >= layers,
        "layers were submitted without a sync in between (longest unsynced run " +
            std::to_string(run) + " >= " + std::to_string(layers) + ")");

  // ... and the token was still final when decode() returned, which the fake
  // only allows if a sync happened: no launch may be in flight now.
  check(fake_bm::pending == 0,
        "no launch is still in flight when Session::decode() returns");

  // A non-waiting launch means the runtime saw an overlap; a sync after every
  // launch would make this 0.
  check(fake_bm::overlap_launches > 0, "launches overlapped in the runtime queue");
}

// --- 3: the layers are followed by a sync, and only then by lm_head --------
// This is the acceptance criterion "lm_head 前存在同步边界". Without it the
// engine would read a hidden state the TPU has not finished writing; the
// lm_head launch's own sync cannot stand in for it, because it happens after
// the read has already been handed to the runtime.
void test_lm_head_runs_after_a_boundary() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  auto s = f.eng.new_session();
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  check(prefill_ready(s.get(), prompt, 8), "prefill succeeds");

  fake_bm::reset();
  check(step(s.get()) >= 0, "decode returns a token");

  int lb = -1, lm_at = -1;
  for (size_t i = 0; i < fake_bm::launches.size(); i++) {
    if (fake_bm::launches[i].net.rfind("block_cache_", 0) == 0) lb = static_cast<int>(i);
    if (fake_bm::launches[i].net == "lm_head") lm_at = static_cast<int>(i);
  }
  check(lm_at >= 0, "lm_head was launched");
  check(lb >= 0, "decode layers were launched");
  check(lm_at > lb, "lm_head is launched after every decode layer");

  // A sync point records how many launches existed when the sync ran, so a
  // boundary between the last layer and lm_head is a p with lb < p <= lm_at.
  bool boundary = false;
  for (size_t p : fake_bm::sync_points)
    if (static_cast<int>(p) > lb && static_cast<int>(p) <= lm_at) boundary = true;
  check(boundary,
        "a sync sits between the last decode layer and lm_head (no read of an "
        "unfinished hidden state)");
}

// --- 3b: the session is quiescent when decode() returns -------------------
// Park/unpark, snapshot and the next decode all assume the TPU is done with
// this token's state. A launch left in flight would make those races.
void test_decode_returns_quiescent() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  auto s = f.eng.new_session();
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  check(prefill_ready(s.get(), prompt, 8), "prefill succeeds");

  fake_bm::reset();
  check(step(s.get()) >= 0, "decode returns a token");
  check(!fake_bm::sync_points.empty(), "decode issued at least one sync");
  check(fake_bm::sync_points.back() == fake_bm::launches.size(),
        "the last thing decode() did was bring the TPU to a boundary");
}

// --- 4: no self-copy of conv_state when the graph updates in place ---------
void test_conv_state_not_copied_when_in_place() {
  Fixture f;
  if (!load(&f, /*linear_inplace=*/true)) { check(false, "model loads"); return; }
  auto s = f.eng.new_session();
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  check(prefill_ready(s.get(), prompt, 8), "prefill succeeds");

  fake_bm::reset();
  check(step(s.get()) >= 0, "decode returns a token");
  check(!fake_bm::copied_onto_itself(),
        "no d2d copies a buffer onto its own address (conv_state in place)");
}

// --- 4b: a bmodel that returns a separate conv buffer still gets the copy ---
void test_conv_state_copied_when_not_in_place() {
  Fixture f;
  if (!load(&f, /*linear_inplace=*/false)) { check(false, "model loads"); return; }
  auto s = f.eng.new_session();
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  check(prefill_ready(s.get(), prompt, 8), "prefill succeeds");

  fake_bm::reset();
  check(step(s.get()) >= 0, "decode returns a token");
  // One copy per linear layer, from the graph's output buffer to state_a.
  int linear = 0;
  for (int i = 0; i < f.eng.num_layers(); i++)
    if ((i + 1) % 4 != 0) linear++;
  int copies = 0;
  for (const auto& kv : fake_bm::d2d_counts) copies += kv.second;
  check(copies >= linear,
        "a bmodel with a separate conv_state output still gets it copied back (" +
            std::to_string(copies) + " copies for " + std::to_string(linear) + " linear layers)");
}

// --- 5: rec_state (output 2) keeps its explicit copy -----------------------
void test_rec_state_output_still_copied() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  // Turn the fake linear layer into a 3-output one: rec_state emitted as
  // output 2 at a separate address, which must be copied to state_b.
  for (auto* n : fake_bm::nets) {
    if (n->name.rfind("block_cache_", 0) != 0 || n->out.size() != 2) continue;
    if (n->in.size() < 3) continue;  // FA layer
    bm_device_mem_t rec = fake_bm::mem(fake_bm::alloc_addr(2 * 16 * 16), 2 * 16 * 16);
    bm_device_mem_t* grown = new bm_device_mem_t[3];
    grown[0] = n->out[0];
    grown[1] = n->out[1];
    grown[2] = rec;
    n->out.push_back(rec);
    bm_shape_t* shapes = new bm_shape_t[3];
    shapes[0] = n->out_shape[0];
    shapes[1] = n->out_shape[1];
    shapes[2] = fake_bm::shape4(1, 1, 16, 16);
    n->out_shape.push_back(shapes[2]);
    n->out_dt.push_back(BM_BFLOAT16);
    n->stage.output_mems = grown;
    n->stage.output_shapes = shapes;
    n->info.output_num = 3;
    n->info.output_dtypes = n->out_dt.data();
  }

  auto s = f.eng.new_session();
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  check(prefill_ready(s.get(), prompt, 8), "prefill succeeds");
  fake_bm::reset();
  check(step(s.get()) >= 0, "decode returns a token");

  // The rec_state output must be copied onto state_b (the graph's input 2).
  int rec_copies = 0;
  for (auto* n : fake_bm::nets) {
    if (n->name.rfind("block_cache_", 0) != 0 || n->out.size() != 3) continue;
    const unsigned long long src = n->out[2].u.device.device_addr;
    const unsigned long long dst = n->in[2].u.device.device_addr;
    rec_copies += fake_bm::d2d_counts[{src, dst}];
  }
  check(rec_copies > 0,
        "rec_state output 2 is copied into the graph's rec_state input");
}

// --- 6: failure handling keeps fault/last_error ----------------------------
void test_failed_launch_sets_fault() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  auto s = f.eng.new_session();
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  check(prefill_ready(s.get(), prompt, 8), "prefill succeeds");

  fake_bm::fail_launch = true;
  const int tok = step(s.get());
  check(tok < 0, "a failed layer launch makes decode() fail");
  check(f.eng.fault(), "a failed layer launch sets fault");
  check(!f.eng.last_error().empty(), "last_error is readable after a failed launch");
}

void test_failed_deferred_sync_sets_fault() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  auto s = f.eng.new_session();
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  check(prefill_ready(s.get(), prompt, 8), "prefill succeeds");

  // The layer launches all succeed; the batch sync that closes the decode is
  // what fails. This is the case the eager path could not have: failure of a
  // sync that no longer sits inside the layer loop must still be reported.
  fake_bm::fail_sync = true;
  const int tok = step(s.get());
  check(tok < 0, "a failed deferred sync makes decode() fail");
  check(f.eng.fault(), "a failed deferred sync sets fault");
  check(!f.eng.last_error().empty(), "last_error is readable after a failed sync");
}

// --- 7: prefill still syncs every launch, alignment guard intact -----------
void test_prefill_launches_are_synchronous() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  auto s = f.eng.new_session();
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  unsetenv("LLM_PREFILL_ALIGN");
  fake_bm::reset();
  check(s->prefill(prompt, 8, nullptr, nullptr, 0), "prefill succeeds");

  // 8 rows is below the 64-row alignment, so the whole chunk goes through the
  // decode graphs -- which is itself the alignment guard still being 64.
  // Those launches are a full decode batch and are synced before prefill
  // returns.
  check(fake_bm::launches_of("embedding") == 1, "prefill embeds the chunk");
  check(fake_bm::pending == 0, "prefill returns with nothing in flight");
  // kAlign is 64: 8 < 64 means no prefill block graph ran at all.
  int blocks = 0;
  for (int i = 0; i < 4; i++) blocks += fake_bm::launches_of("block_" + std::to_string(i));
  check(blocks == 0, "a sub-64-row chunk does not use the dynamic prefill graphs");

  // 64 rows does use them, and each is synced on its own: a prefill block
  // launch must never end up in the same unsynced run as the next one.
  auto s2 = f.eng.new_session();
  int big[64];
  for (int i = 0; i < 64; i++) big[i] = i + 1;
  fake_bm::reset();
  check(s2->prefill(big, 64, nullptr, nullptr, 0), "64-row prefill succeeds");
  blocks = 0;
  for (int i = 0; i < 4; i++) blocks += fake_bm::launches_of("block_" + std::to_string(i));
  check(blocks == 4, "a 64-row chunk uses the dynamic prefill graphs (alignment is 64)");
  check(fake_bm::longest_unsynced_run() == 1,
        "every prefill launch is synced on its own (longest unsynced run 1, got " +
            std::to_string(fake_bm::longest_unsynced_run()) + ")");
}

// --- 8: two sessions alternating stay independent -------------------------
// The deferred sync must not let one session's park/unpark read a state the
// TPU is still writing. Two sessions decode alternately; each must end up with
// its own history and its own token stream.
void test_two_sessions_interleaved() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  auto a = f.eng.new_session();
  auto b = f.eng.new_session();
  const int pa[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  const int pb[8] = {41, 42, 43, 44, 45, 46, 47, 48};
  check(prefill_ready(a.get(), pa, 8), "session A prefills");
  check(prefill_ready(b.get(), pb, 8), "session B prefills");
  check(a->token_len() == 8 && b->token_len() == 8, "both sessions hold 8 tokens");

  std::vector<int> ta, tb;
  for (int i = 0; i < 4; i++) {
    ta.push_back(step(a.get()));
    tb.push_back(step(b.get()));
    // Alternate: A then B, so each call parks the other session.
  }
  check(ta.size() == 4 && tb.size() == 4, "both sessions decoded 4 tokens");
  bool ok = true;
  for (int t : ta) ok = ok && t >= 0;
  for (int t : tb) ok = ok && t >= 0;
  check(ok, "interleaved decodes all succeed");
  check(a->token_len() == 12, "session A history advanced to 12, got " +
                                  std::to_string(a->token_len()));
  check(b->token_len() == 12, "session B history advanced to 12, got " +
                                  std::to_string(b->token_len()));

  // Snapshot A and restore into a third session. A restored session must be a
  // *continuation*, not just a state blob: its next embedding input has to be
  // exactly the token A's lm_head produced last (that token is not in KV yet --
  // decode() embeds it), and the token stream after it must match A's.
  int expected_input = ta.back();
  void* snap = a->snapshot();
  check(snap != nullptr, "snapshot of an active session succeeds");
  a->decode();  // advancing A must not change C's restored last-token input
  fake_bm::launches.clear();
  if (snap) {
    auto c = f.eng.new_session();
    check(c->restore(snap), "restore into a fresh session succeeds");
    check(c->token_len() == 12, "restored session has A's history");
    int inputs = 0;
    for (int i = 0; i < 4; i++) {
      int restored = c->decode();
      check(restored >= 0, "restored decode succeeds at step " + std::to_string(i));
      for (const auto& launch : fake_bm::launches) {
        if (launch.net == "embedding_cache") {
          inputs++;
          check(launch.first_input == expected_input,
                "restore supplies the saved/previous token, got " +
                    std::to_string(launch.first_input) + ", expected " +
                    std::to_string(expected_input));
        }
      }
      fake_bm::launches.clear();
      expected_input = restored;
    }
    check(inputs == 4, "restored decode supplies four embedding_cache tokens");
    check(!f.eng.fault(), "restore then decode is valid and does not fault");
    f.eng.free_snapshot(snap);
  }
}

// --- 9: restore -> extend, the prefix-cache recipe -------------------------
// The scheduler's resume path is restore() then extend() with the rest of the
// prompt; it never decodes in between. So extend() must consume the tokens
// against the *restored* state: the FA layers have to see the snapshot's KV as
// past KV (block_kv, input 2/3 sized to the snapshot's length), and the first
// new token has to land in KV slot == snapshot length. Those are the numbers
// that quietly go wrong if the restored length is not honoured, and neither
// shows up in a token-equality check on the fake model.
void test_restore_then_extend_continues_the_snapshot() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  const int kCut = 8;
  auto a = f.eng.new_session();
  check(prefill_ready(a.get(), prompt, 8), "session prefills");
  void* snap = a->snapshot();
  check(snap != nullptr, "snapshot at the prefill boundary");
  // Advance the original so the snapshot is not simply "the current state".
  check(a->decode() >= 0 && a->decode() >= 0, "the original session advances past it");

  // --- a 64-row extend takes the prefill path --------------------------
  auto c = f.eng.new_session();
  check(c->restore(snap), "restore into a fresh session");
  int more[64];
  for (int i = 0; i < 64; i++) more[i] = 100 + i;

  fake_bm::reset();
  fake_bm::vocab = 30000;  // keep the fixture's id observation meaningful
  check(c->extend(more, 64, nullptr, nullptr, 0), "64-row extend after restore succeeds");
  check(!f.eng.fault(), "extend after restore does not fault");
  check(c->token_len() == kCut + 64, "extend appends to the restored history: " +
                                         std::to_string(c->token_len()) + " == 72");

  // The FA layer must have been handed exactly the snapshot's KV as past KV,
  // sized to the snapshot's length and not to the (now longer) original
  // session's. The engine builds that view itself, so the launch's input-2
  // shape -- [1, past_len, 4, d] -- is the measurement.
  int kv_launches = 0, past_len = -1;
  for (const auto& l : fake_bm::launches) {
    if (l.net != "block_kv_3") continue;
    kv_launches++;
    if (l.in_dims.size() > 2 && l.in_dims[2].size() > 1) past_len = l.in_dims[2][1];
  }
  check(kv_launches == 1,
        "extend after restore runs the history graph once for the FA layer, got " +
            std::to_string(kv_launches));
  check(past_len == kCut,
        "the history graph is given exactly the snapshot's past KV (past_len " +
            std::to_string(past_len) + " == " + std::to_string(kCut) + ")");

  // Only the 64 new rows are prefilled -- not the restored prefix again.
  int block_rows = -1;
  for (const auto& l : fake_bm::launches) {
    if (l.net != "block_0" || l.in_dims.empty() || l.in_dims[0].size() < 2) continue;
    block_rows = l.in_dims[0][1];
  }
  check(block_rows == 64,
        "extend prefills only the 64 new rows (block_ row count " +
            std::to_string(block_rows) + " == 64)");

  // No new-token row may be written before the prefix: a linear layer's state
  // is rewritten in full, but the FA KV append starts at slot kCut.
  auto linear_layer_ok = true;
  for (const auto& l : fake_bm::launches) {
    if (l.net.rfind("block_kv_", 0) == 0) linear_layer_ok = linear_layer_ok && past_len == kCut;
  }
  check(linear_layer_ok, "no FA KV row is written before the restored prefix");

  // The token stream continues from the extended prompt, not from the prefix.
  check(c->decode() >= 0, "decode after restore+extend succeeds");
  check(c->token_len() == kCut + 64,
        "the first decode hands back extend's pending token without advancing KV");
  check(c->decode() >= 0 && c->token_len() == kCut + 65,
        "the next decode advances past the extended prompt");

  // --- a short extend replays through the decode graphs ----------------
  // Below the 64-row prefill alignment the rows go through the decode graphs
  // one at a time, writing FA KV directly. The first of them must land in slot
  // kCut, i.e. immediately after the restored prefix.
  auto d = f.eng.new_session();
  check(d->restore(snap), "restore into a second fresh session");
  const int few[4] = {200, 201, 202, 203};
  fake_bm::reset();
  fake_bm::vocab = 30000;
  check(d->extend(few, 4, nullptr, nullptr, 0), "4-row extend after restore succeeds");
  check(d->token_len() == kCut + 4, "the short extend also appends to the restored history");

  // block_cache_3's k_past is the session's KV buffer; the engine presents the
  // new token's slot as a view at cur_pos * kv_bytes.
  unsigned long long kv_base = 0;
  int kv_bytes = 0;
  for (auto* n : fake_bm::nets) {
    if (n->name == "block_cache_3") {
      kv_base = n->in[3].u.device.device_addr;
      kv_bytes = static_cast<int>(n->out[1].size);
    }
  }
  unsigned long long first_kv_slot = 0;
  bool saw_kv_write = false;
  for (const auto& l : fake_bm::launches) {
    if (l.net != "block_cache_3") continue;
    // out[1] is k_new; [0] is the hidden state, [2] v_new.
    if (l.out_addrs.size() < 2) continue;
    if (!saw_kv_write) first_kv_slot = l.out_addrs[1];
    saw_kv_write = true;
  }
  check(saw_kv_write, "the short extend wrote FA KV through the decode graphs");
  check(kv_bytes > 0 && first_kv_slot == kv_base + static_cast<unsigned long long>(kCut) * kv_bytes,
        "the first appended FA KV row goes to slot " + std::to_string(kCut) +
            " (addr " + std::to_string(first_kv_slot) + " == base+slot*kv_bytes)");

  f.eng.free_snapshot(snap);
}

// --- 10: an illegal token id is rejected before any graph is submitted -----
// The embedding graph gathers by id, so an out-of-range id is an out-of-bounds
// device read. The TPU cannot reject that as a bad argument -- it returns
// garbage or trips the 120 s driver timeout and oopses the board -- so the
// engine has to refuse the prompt itself, before the first launch, and must
// not mark the device faulted (the caller's bug is not a hardware failure and
// the board is still usable).
void test_out_of_range_token_is_rejected_before_any_launch() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  fake_bm::vocab = 30000;
  f.eng.set_vocab_size(fake_bm::vocab);

  auto s = f.eng.new_session();
  const int good[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  check(prefill_ready(s.get(), good, 8), "a valid prompt prefills");

  // Too large, negative, and one bad id in the middle of an otherwise valid
  // prompt are all the same class of error.
  const int too_big[4] = {1, 2, fake_bm::vocab, 4};
  const int negative[4] = {1, -5, 3, 4};
  for (const auto* bad : {too_big, negative}) {
    fake_bm::reset();
    fake_bm::vocab = 30000;
    const bool ok = s->prefill(bad, 4, nullptr, nullptr, 0);
    check(!ok, "a prompt with an out-of-range id is rejected");
    check(fake_bm::launches.empty(),
          "nothing was submitted to the NPU for a rejected prompt");
    check(fake_bm::out_of_range_id_launches == 0,
          "no graph ever saw the out-of-range id");
    check(!f.eng.fault(),
          "an out-of-range id is a caller error, not an NPU fault");
    check(f.eng.last_error().find("token") != std::string::npos,
          "the error names the token problem: " + f.eng.last_error());
  }

  // The session is untouched: it still holds its 8 tokens and still decodes.
  check(s->token_len() == 8, "a rejected prompt leaves the session as it was, got " +
                                 std::to_string(s->token_len()));
  check(s->decode() >= 0, "the session still decodes after a rejected prompt");
  check(!f.eng.fault(), "and the device is still usable");
}

// --- 11: a snapshot taken before the pending token is handed out ----------
// prefill/extend sample a token that the *first* decode() returns without
// running the NPU. A snapshot taken in that window, restored elsewhere, must
// reproduce that hand-back -- if it dropped `pending`, the restored session
// would start one token later and the two streams would differ by one.
void test_snapshot_keeps_the_pending_token() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};

  auto a = f.eng.new_session();
  check(a->prefill(prompt, 8, nullptr, nullptr, 0), "prefill succeeds");
  // No decode: the sampled token is still pending.
  void* snap = a->snapshot();
  check(snap != nullptr, "snapshot with a pending token succeeds");
  const int from_a = a->decode();
  check(from_a >= 0, "the original hands out its pending token");
  fake_bm::launches.clear();
  if (snap) {
    auto c = f.eng.new_session();
    check(c->restore(snap), "restore into a fresh session");
    check(c->token_len() == 8, "the restored session holds the same 8 tokens");
    const int from_c = c->decode();
    check(from_c == from_a,
          "the restored session hands back the same pending token, got " +
              std::to_string(from_c) + ", want " + std::to_string(from_a));
    check(fake_bm::launches.empty(),
          "handing back a pending token runs no graph");
    f.eng.free_snapshot(snap);
  }
}

// --- 13: fresh prefill does not clear the FA K/V buffers (MYS-2477) -------
// A fresh prefill used to zero all 40 layers' state, and on the 128k model 10
// of those are the FA K/V buffers: 2 x 131072 slots x 2 KB = 128 MiB each,
// 2.50 GiB per new session, measured 44 ms of memset -- 6.2% of a 64-row first
// token (docs/research/fresh-prefill-fa-state.md).
// It was never needed: `history` becomes 0 on that path, so no FA slot belongs
// to the session, and none of the three readers of these buffers can reach a
// slot that is not written: the prefill graph writes [0, L) through its own
// output, a decode writes exactly slot `cur_pos`, and the decode mask holds
// mask_value for every slot in [cur_pos, win).
//
// What must stay: the linear conv/rec state is still zeroed (the decode graphs
// read it in place and a sub-64-row prompt is replayed entirely through them),
// and the load-time zeroing of every state buffer is still what makes leftover
// slots finite (see the next test).
namespace {

// Device addresses of the fixture's state buffers, by role. The fixture's FA
// layer is index 3 (kFaInterval), everything else is linear.
struct StateAddrs {
  unsigned long long fa_k = 0, fa_v = 0, fa_k_size = 0, fa_v_size = 0;
  unsigned long long lin_conv = 0, lin_rec = 0;
};

StateAddrs state_addrs(const cv84x6::Engine& eng) {
  StateAddrs a;
  (void)eng;
  for (auto* n : fake_bm::nets) {
    if (n->name == "block_cache_3") {
      a.fa_k = n->in[3].u.device.device_addr;
      a.fa_v = n->in[4].u.device.device_addr;
      a.fa_k_size = n->in[3].size;
      a.fa_v_size = n->in[4].size;
    } else if (n->name == "block_cache_0") {
      a.lin_conv = n->in[1].u.device.device_addr;
      a.lin_rec = n->in[2].u.device.device_addr;
    }
  }
  return a;
}

// Bytes the fixture's FA graph writes per KV slot (one token of K, one of V).
int fa_slot_bytes() {
  for (auto* n : fake_bm::nets)
    if (n->name == "block_cache_3") return static_cast<int>(n->out[1].size);
  return 0;
}

// Plant a marker over the whole FA K/V buffers, standing in for the KV a
// previous, longer session left behind in the shared resident buffers.
void plant_stale_kv(const StateAddrs& a, int v) {
  for (unsigned long long i = 0; i < a.fa_k_size; i++) fake_bm::write_byte(a.fa_k + i, v);
  for (unsigned long long i = 0; i < a.fa_v_size; i++) fake_bm::write_byte(a.fa_v + i, v);
}

std::vector<unsigned char> snapshot_bytes(unsigned long long addr, size_t len) {
  std::vector<unsigned char> b(len);
  for (size_t i = 0; i < len; i++) b[i] = static_cast<unsigned char>(fake_bm::read_byte(addr + i));
  return b;
}

}  // namespace

void test_fresh_prefill_leaves_fa_state_alone() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  const StateAddrs a = state_addrs(f.eng);
  const int slot = fa_slot_bytes();
  check(a.fa_k != 0 && a.fa_v != 0 && slot > 0, "the fixture exposes its FA state buffers");

  auto s = f.eng.new_session();
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  plant_stale_kv(a, 0x5A);  // KV left over from a previous session
  fake_bm::memsets.clear();
  check(s->prefill(prompt, 8, nullptr, nullptr, 0), "a fresh prefill succeeds");

  check(fake_bm::memsets_of(a.fa_k) == 0,
        "a fresh prefill does not memset the FA K buffer (" +
            std::to_string(fake_bm::memsets_of(a.fa_k)) + " clears)");
  check(fake_bm::memsets_of(a.fa_v) == 0,
        "a fresh prefill does not memset the FA V buffer (" +
            std::to_string(fake_bm::memsets_of(a.fa_v)) + " clears)");
  // The linear state is a different matter: the decode graphs read conv/rec in
  // place and a prompt below the 64-row alignment is replayed through them, so
  // a leftover value there would change the answer. It must still be cleared.
  check(fake_bm::memsets_of(a.lin_conv) > 0, "the linear conv_state is still zeroed");
  check(fake_bm::memsets_of(a.lin_rec) > 0, "the linear rec_state is still zeroed");

  // Only the session's own slots were written; the stale KV past them is
  // untouched, which is the whole point (2.50 GiB not written per session).
  check(!fake_bm::bytes_are(a.fa_k, static_cast<size_t>(8) * slot, 0x5A),
        "the 8 prefilled rows were written into FA KV slots [0, 8)");
  check(fake_bm::bytes_are(a.fa_k + static_cast<size_t>(8) * slot,
                           a.fa_k_size - static_cast<size_t>(8) * slot, 0x5A),
        "the FA K slots past the prompt still hold the previous session's bytes");
  check(fake_bm::bytes_are(a.fa_v + static_cast<size_t>(8) * slot,
                           a.fa_v_size - static_cast<size_t>(8) * slot, 0x5A),
        "the FA V slots past the prompt still hold the previous session's bytes");

  // Decode never cleared them either, before or after this change, and it must
  // write exactly slot `history` -- not slot 0 or a stale one.
  fake_bm::memsets.clear();
  const int tok = s->decode();
  check(tok >= 0 && tok != -1, "the first decode hands back prefill's token");
  check(fake_bm::memsets_of(a.fa_k) == 0, "a decode does not memset the FA K buffer");
  check(s->decode() >= 0, "a decode step runs");
  check(fake_bm::memsets_of(a.fa_k) == 0, "a decode step does not memset the FA K buffer");
  check(s->token_len() == 9, "history advanced to 9, got " + std::to_string(s->token_len()));

  // A second fresh prefill on the same session resets history and again pays no
  // FA clear: that path discards the old session entirely.
  fake_bm::memsets.clear();
  check(s->prefill(prompt, 8, nullptr, nullptr, 0), "a second fresh prefill succeeds");
  check(s->token_len() == 8, "the fresh prefill reset the history to the new prompt (8)");
  check(fake_bm::memsets_of(a.fa_k) == 0 && fake_bm::memsets_of(a.fa_v) == 0,
        "a replaced session still does not memset the FA buffers");
  check(fake_bm::memsets_of(a.lin_conv) > 0,
        "a replaced session does clear the linear state");

  // The invariant that makes all of the above sound: a fresh prefill leaves the
  // session with history 0. It has to hold even when the prefill fails partway
  // -- on the failure path `history` is the only thing that says how much KV
  // the session owns, and it must not keep pointing at the discarded session's
  // slots. `activate()` establishes it, before any work that can fail.
  check(s->decode() >= 0 && s->decode() >= 0,
        "the session advances before the failing prefill");
  const int before = s->token_len();
  check(before > 8, "the session holds a history to lose, got " + std::to_string(before));
  fake_bm::fail_launch = true;
  check(!s->prefill(prompt, 8, nullptr, nullptr, 0), "a prefill whose launch fails reports it");
  check(s->token_len() == 0,
        "a failed fresh prefill leaves history at 0, got " + std::to_string(s->token_len()));
}

// --- 13b: load-time zeroing and restore-time clearing are both still there --
// The FA buffers are only ever *written* by graphs, so their contents are
// finite once they have been zeroed -- and that zeroing happens here, once, at
// load (plus the block_kv template inputs, the demo's anti-NaN measure). It is
// the parenthesis that makes skipping the per-session clear sound.
//
// restore() is the opposite case: it lays a snapshot down over [0, len) and
// then decodes at `len`, so the slots past the snapshot *are* reachable. It
// must keep clearing the whole buffer, otherwise a previous longer session's
// KV would sit exactly where the restored session is about to append.
void test_load_and_restore_still_clear_state() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  const StateAddrs a = state_addrs(f.eng);
  check(fake_bm::memsets_of(a.fa_k) == 1 && fake_bm::memsets_of(a.fa_v) == 1,
        "load zeroes each FA state buffer exactly once");
  check(fake_bm::memset_bytes_of(a.fa_k) == a.fa_k_size,
        "load zeroes the FA K buffer whole (" +
            std::to_string(fake_bm::memset_bytes_of(a.fa_k)) + " of " +
            std::to_string(a.fa_k_size) + " bytes)");
  // The block_kv template's past-KV inputs: the demo's explicit anti-NaN clear.
  for (auto* n : fake_bm::nets) {
    if (n->name != "block_kv_3") continue;
    check(fake_bm::memsets_of(n->in[2].u.device.device_addr) > 0,
          "load zeroes the block_kv template's past-K input");
    check(fake_bm::memsets_of(n->in[3].u.device.device_addr) > 0,
          "load zeroes the block_kv template's past-V input");
  }

  const int slot = fa_slot_bytes();
  auto s = f.eng.new_session();
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  check(prefill_ready(s.get(), prompt, 8), "a session prefills to length 8");
  void* snap = s->snapshot();
  check(snap != nullptr, "snapshot at length 8");
  // Leave a longer session's KV in the shared resident buffers, so a restore
  // that stopped clearing would append right after the snapshot into it.
  check(s->decode() >= 0, "the snapshot's session advances");
  plant_stale_kv(a, 0x5A);

  auto c = f.eng.new_session();
  fake_bm::memsets.clear();
  check(c->restore(snap), "restore into a fresh session succeeds");
  check(fake_bm::memsets_of(a.fa_k) > 0 && fake_bm::memsets_of(a.fa_v) > 0,
        "restore still clears the FA K/V buffers");
  check(fake_bm::bytes_are(a.fa_k + static_cast<size_t>(8) * slot,
                           a.fa_k_size - static_cast<size_t>(8) * slot, 0),
        "the FA K slots past the snapshot are clean after a restore");
  check(fake_bm::bytes_are(a.fa_v + static_cast<size_t>(8) * slot,
                           a.fa_v_size - static_cast<size_t>(8) * slot, 0),
        "the FA V slots past the snapshot are clean after a restore");
  check(!fake_bm::bytes_are(a.fa_k, static_cast<size_t>(8) * slot, 0x5A),
        "and the snapshot's own KV was laid down over [0, 8)");
  check(c->token_len() == 8, "the restored session has the snapshot's length");
  f.eng.free_snapshot(snap);
}

// --- 13c: park/unpark still carries a session's KV across a resident switch --
// Skipping the FA clear moves the risk to the state swap: two sessions share
// one set of resident buffers, and only park()/unpark() keep them apart. If a
// fresh prefill did not leave the other session's parked copy intact, or if
// unpark stopped copying [0, history), session A would decode from B's KV --
// silently wrong tokens rather than a crash, which is why it is checked on the
// bytes and not on a token id.
void test_park_unpark_keeps_kv_across_resident_switch() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  const StateAddrs a = state_addrs(f.eng);
  const int slot = fa_slot_bytes();

  auto solo = f.eng.new_session();
  auto other = f.eng.new_session();
  const int pa[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  const int pb[8] = {41, 42, 43, 44, 45, 46, 47, 48};

  // A prefills and takes one decode step, so its KV is 9 slots deep.
  check(prefill_ready(solo.get(), pa, 8), "session A prefills");
  check(solo->decode() >= 0, "session A decodes once");
  check(solo->token_len() == 9, "session A holds 9 KV slots");
  const auto a_kv = snapshot_bytes(a.fa_k, static_cast<size_t>(9) * slot);
  const auto a_v = snapshot_bytes(a.fa_v, static_cast<size_t>(9) * slot);
  const auto slot9_before = snapshot_bytes(a.fa_k + static_cast<size_t>(9) * slot,
                                           static_cast<size_t>(slot));

  // B fresh-prefills: it parks A and then writes its own KV over slots [0, 8)
  // of the shared buffers. Without the park that write would be A's data.
  check(prefill_ready(other.get(), pb, 8), "session B fresh-prefills while A is parked");
  check(other->token_len() == 8, "session B holds its own 8 KV slots");
  const auto b_kv = snapshot_bytes(a.fa_k, static_cast<size_t>(8) * slot);
  check(!fake_bm::bytes_are(a.fa_k, static_cast<size_t>(9) * slot, a_kv[0]),
        "B's prefill did overwrite the shared FA buffers (so the check is live)");
  check(snapshot_bytes(a.fa_k, static_cast<size_t>(9) * slot) != a_kv,
        "the resident FA K no longer holds A's KV while B is resident");

  // A comes back: unpark must lay its own [0, 9) down again.
  check(solo->decode() >= 0, "session A decodes after B was resident");
  check(snapshot_bytes(a.fa_k, static_cast<size_t>(9) * slot) == a_kv,
        "unpark restored A's FA K slots [0, 9) exactly");
  check(snapshot_bytes(a.fa_v, static_cast<size_t>(9) * slot) == a_v,
        "unpark restored A's FA V slots [0, 9) exactly");
  check(solo->token_len() == 10, "A's history advanced to 10, got " +
                                     std::to_string(solo->token_len()));

  // A's new KV went to slot 9, the one after its own history -- not to slot 0
  // and not over the row it just unparked.
  const auto slot9_after = snapshot_bytes(a.fa_k + static_cast<size_t>(9) * slot,
                                          static_cast<size_t>(slot));
  check(slot9_before != slot9_after,
        "A's second decode wrote a new KV row at slot 9");

  // And B survives the round trip in the other direction: switching back must
  // put B's own 8 slots in place, from the copy the park above took.
  check(other->decode() >= 0, "session B decodes after A was resident again");
  check(snapshot_bytes(a.fa_k, static_cast<size_t>(8) * slot) == b_kv,
        "unpark restored B's FA K slots [0, 8) exactly");
  check(other->token_len() == 9, "B's history is its own (9), got " +
                                     std::to_string(other->token_len()));
}

// --- 12b: decode on a restored session needs the snapshot's last token -----
// The old restore() set last_id = -1, so decode() fed id -1 to the embedding
// graph: an out-of-bounds gather that reads whatever is before the table
// (silently wrong tokens) or faults. A snapshot must carry the token, and a
// session with no token at all must be refused, not launched.
void test_decode_rejects_a_missing_last_token() {
  Fixture f;
  if (!load(&f)) { check(false, "model loads"); return; }
  auto s = f.eng.new_session();
  // Empty session: no KV, no token. decode() must refuse.
  fake_bm::reset();
  check(s->decode() < 0, "decode on an empty session is refused");
  check(fake_bm::launches.empty(), "and submits nothing");
  check(!f.eng.fault(), "an empty-session decode is not an NPU fault");
}

// --- 14: a one-shot mask override belongs to ONE prefill of ONE session ------
// The header says: "Override the prefill attention mask for the next prefill()
// only." The implementation kept the per-row visibility in Engine::Impl and
// cleared it only on prefill's success path, so it outlived the call it was
// meant for -- and because Engine::Impl is shared, another session adopting it
// is a cross-session leak, not merely a stale value.
//
// These tests pin the contract down from each direction: the next prefill of
// the same session, an unrelated session on the same engine, the decode tail
// that replays prompt rows through the decode graphs, a failed prefill, and
// session teardown.

// 14a: the override applies to exactly the prefill that follows it, then stops.
// A second prefill on the SAME session must be back to causal, whatever the
// first one was handed.
void test_visibility_is_consumed_by_the_next_prefill_only() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  // 64 rows is the alignment the prefill graph runs at: a shorter prompt is
  // replayed through the decode graphs and never reaches the masked prefill.
  const int n = 64;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);
  auto s = f.eng.new_session();

  // First prefill: install a mask where every row sees every key.
  auto wide = wide_matrix(n);
  check(s->set_prefill_visibility(wide.data(), n), "set_prefill_visibility accepts an n x n matrix");
  fake_bm::launches.clear();
  check(s->prefill(prompt.data(), n, nullptr, nullptr, 0), "the first prefill succeeds");
  auto masked = fake_bm::masked_prefills();
  check(!masked.empty(), "the prefill FA graph was launched with a mask input");
  if (!masked.empty()) {
    check(masked.back()->mask_dims == std::vector<int>({1, 1, n, n}),
          "the submitted mask has the caller's shape");
    // The last row can only see every key if the override was applied -- a
    // causal mask would hide everything past the diagonal.
    check(row_sees_ahead(masked.back()->mask_visible[0], 0),
          "the submitted mask is the caller's bidirectional structure, not causal");
  }

  // Second prefill on the SAME session, with no new override: must be causal.
  fake_bm::launches.clear();
  check(s->prefill(prompt.data(), n, nullptr, nullptr, 0), "the second prefill succeeds");
  masked = fake_bm::masked_prefills();
  check(!masked.empty(), "the second prefill also launches the masked FA graph");
  if (!masked.empty()) {
    bool all_causal = true;
    for (int r = 0; r < n; r++)
      if (!row_is_causal(masked.back()->mask_visible[r], r, n)) all_causal = false;
    check(all_causal, "a prefill with no new override gets the default causal mask, "
                      "not the previous call's matrix");
  }
}

// 14b: the override does not leak to another session on the same engine.
// This is the isolation half: Engine::Impl is shared, the per-row visibility
// used to live there, and any other session's prefill picked it up.
void test_visibility_does_not_leak_to_another_session() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  // 64 rows: the alignment the masked prefill graph runs at.
  const int n = 64;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);
  auto a = f.eng.new_session();
  auto b = f.eng.new_session();

  // A installs a mask for its own prefill...
  auto wide = wide_matrix(n);
  check(a->set_prefill_visibility(wide.data(), n), "session A installs a matrix");
  check(a->prefill(prompt.data(), n, nullptr, nullptr, 0), "session A prefills");

  // ...and B, which never set one, must still get a causal mask.
  fake_bm::launches.clear();
  check(b->prefill(prompt.data(), n, nullptr, nullptr, 0), "session B prefills");
  auto masked = fake_bm::masked_prefills();
  check(!masked.empty(), "session B launched the masked FA graph");
  if (!masked.empty()) {
    bool all_causal = true;
    for (int r = 0; r < n; r++)
      if (!row_is_causal(masked.back()->mask_visible[r], r, n)) all_causal = false;
    check(all_causal,
          "session B's prefill is causal -- session A's override did not leak into it");
  }

  // And B's prefill must not have consumed anything of A's either: A's next
  // prefill, after reinstalling, still honours its own matrix.
  check(a->set_prefill_visibility(wide.data(), n), "session A installs a matrix again");
  fake_bm::launches.clear();
  check(a->prefill(prompt.data(), n, nullptr, nullptr, 0), "session A prefills again");
  masked = fake_bm::masked_prefills();
  if (!masked.empty())
    check(row_sees_ahead(masked.back()->mask_visible[0], 0),
          "session A's own override still applies to its own next prefill");
}

// 14c: a REJECTED prompt (a caller error, so the engine can keep running)
// consumes the override. The success path was the only one that cleared it, so
// a caller whose prefill failed left a live matrix for the next prefill.
void test_visibility_is_cleared_when_a_prompt_is_rejected() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  f.eng.set_vocab_size(100);
  const int n = 64;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);
  auto s = f.eng.new_session();

  auto wide = wide_matrix(n);
  check(s->set_prefill_visibility(wide.data(), n), "install a matrix");
  std::vector<int> bad = prompt;
  bad[n - 1] = 9999;
  check(!s->prefill(bad.data(), n, nullptr, nullptr, 0), "a prompt with an out-of-range id is rejected");
  check(!f.eng.fault(), "a caller error does not fault the engine");

  // The session recovers, but the override must not have survived the rejected
  // call: its next prefill gets the default causal structure.
  fake_bm::launches.clear();
  check(s->prefill(prompt.data(), n, nullptr, nullptr, 0), "the session recovers with a valid prompt");
  auto masked = fake_bm::masked_prefills();
  check(!masked.empty(), "the recovery prefill launched the masked FA graph");
  if (!masked.empty()) {
    bool all_causal = true;
    for (int r = 0; r < n; r++)
      if (!row_is_causal(masked.back()->mask_visible[r], r, n)) all_causal = false;
    check(all_causal, "the rejected prefill consumed the override; the next one is causal");
  }
}

// 14d: a plain decode() never carries ANOTHER session's prefill override.
//
// This is the leak that matters most: decode_layers() reads the engine-wide
// per-row matrix, so a matrix left behind by a failed prefill did not just
// change the next prefill -- it changed every later decode() of every session
// on the engine, making a causal step attend over KV slots it must not see.
void test_a_plain_decode_does_not_carry_another_sessions_override() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  f.eng.set_vocab_size(100);
  const int n = 64;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);

  // Session B: a short, entirely ordinary conversation.
  auto b = f.eng.new_session();
  check(b->prefill(prompt.data(), 8, nullptr, nullptr, 0), "session B prefills 8 rows");
  check(b->decode() >= 0, "session B decodes once");
  const int b_len = b->token_len();
  check(b_len == 8, "session B's history is 8, got " + std::to_string(b_len));

  // Session A installs an all-visible 64x64 matrix and then has its prefill
  // REJECTED -- a caller error, so the engine keeps running and the matrix
  // stays behind on the success-path-only clear.
  auto a = f.eng.new_session();
  auto wide = wide_matrix(n);
  check(a->set_prefill_visibility(wide.data(), n), "session A installs a matrix");
  std::vector<int> bad = prompt;
  bad[n - 1] = 9999;
  check(!a->prefill(bad.data(), n, nullptr, nullptr, 0), "session A's prefill is rejected");
  check(!f.eng.fault(), "a rejected prompt does not fault the engine");

  // B's next decode is a causal step at slot 8: exactly 8 keys visible.
  fake_bm::launches.clear();
  check(b->decode() >= 0, "session B decodes again");
  int masks = 0;
  for (const auto& l : fake_bm::launches) {
    if (l.net != "block_cache_3" || !l.has_mask || l.mask_visible.empty()) continue;
    masks++;
    int visible = 0;
    for (auto v : l.mask_visible[0]) visible += v ? 1 : 0;
    check(row_is_decode_causal(l.mask_visible[0], b_len),
          "session B's decode mask covers exactly its own " + std::to_string(b_len) +
              " keys (" + std::to_string(visible) + " visible); it must not pick up "
              "another session's 64-row override");
  }
  check(masks > 0, "the decode's FA graph did submit a mask");
}

// 14e: a session destroyed mid-override must not leave the matrix behind.
// The destructor frees the session's park buffers; the shared per-row matrix
// is engine state, so it has to be released with the session that owns it.
void test_visibility_is_released_with_its_session() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  const int n = 64;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);
  auto survivor = f.eng.new_session();

  {
    auto doomed = f.eng.new_session();
    auto wide = wide_matrix(n);
    check(doomed->set_prefill_visibility(wide.data(), n), "the doomed session installs a matrix");
    // Destroyed without ever prefilling: the override is still pending.
  }
  // No set_prefill_visibility on `survivor`, so it must be causal.
  fake_bm::launches.clear();
  check(survivor->prefill(prompt.data(), n, nullptr, nullptr, 0), "the surviving session prefills");
  auto masked = fake_bm::masked_prefills();
  check(!masked.empty(), "the survivor launched the masked FA graph");
  if (!masked.empty()) {
    bool all_causal = true;
    for (int r = 0; r < n; r++)
      if (!row_is_causal(masked.back()->mask_visible[r], r, n)) all_causal = false;
    check(all_causal,
          "a destroyed session's pending override did not reach another session");
  }
}

// 14f: the engine-wide "a mask was used, so always clear FA" flag must not
// outlive the session that set it.
//
// `mask_override_used` made EVERY later fresh prefill on the engine memset the
// whole FA K/V pair (2.50 GiB, 44 ms on the board). The header's "next prefill
// only" says nothing of the sort: once no session holds an override, a fresh
// prefill is back to the cheap path.
void test_a_mask_override_does_not_make_every_later_prefill_clear_fa() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  const StateAddrs a = state_addrs(f.eng);
  const int n = 64;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);

  {
    auto s = f.eng.new_session();
    auto wide = wide_matrix(n);
    check(s->set_prefill_visibility(wide.data(), n), "a session installs an override");
    check(s->prefill(prompt.data(), n, nullptr, nullptr, 0), "that prefill runs");
  }  // session destroyed: no override is live anywhere on this engine

  auto later = f.eng.new_session();
  fake_bm::memsets.clear();
  check(later->prefill(prompt.data(), n, nullptr, nullptr, 0), "a later prefill runs");
  check(fake_bm::memsets_of(a.fa_k) == 0,
        "a fresh prefill with no live override does not memset the FA K buffer (" +
            std::to_string(fake_bm::memsets_of(a.fa_k)) + " clears)");
  check(fake_bm::memsets_of(a.fa_v) == 0,
        "a fresh prefill with no live override does not memset the FA V buffer (" +
            std::to_string(fake_bm::memsets_of(a.fa_v)) + " clears)");
}

// --- 15: R1 -- a tail row the engine cannot honour is refused, not narrowed
// The header used to promise that a prefill's replay tail "sees one structure"
// with the prefill graphs. It cannot: a replayed row is a decode step, and a
// decode step only has the KV slots written before it -- so a readout row that
// must see a *later* token of its own block got a causal mask instead, and the
// prefill returned success with the model's structure silently changed.
//
// The contract now is the one the hardware can keep: a request the execution
// cannot represent fails before any session state is touched, naming the row
// and key involved. A prompt that fits the prefill graphs (n <= alignment) has
// no replay at all, so a non-causal matrix over it still applies in full.
void test_a_tail_row_that_cannot_see_its_block_is_refused() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  const int al = f.eng.new_session()->prefill_alignment();
  check(al == 64, "the fixture's prefill alignment is 64, got " + std::to_string(al));

  auto s = f.eng.new_session();
  // 100 rows: the prefill graph runs [0, 64), rows 64..99 are replayed. Ask
  // row 64 to see key 65 -- exactly the "readout sees the next token of its
  // block" relation a block mask produces and a replay cannot.
  const int n = 100;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);
  auto m = causal_matrix(n);
  m[static_cast<size_t>(64) * n + 65] = 1;

  check(s->set_prefill_visibility(m.data(), n),
        "the matrix is accepted: sizing is the prompt's, not a chunk's");
  const int len_before = s->token_len();
  check(!s->prefill(prompt.data(), n, nullptr, nullptr, 0),
        "a prompt whose replay tail needs a future key is refused");
  check(!f.eng.fault(), "and it is a caller error, not an NPU fault");
  check(s->token_len() == len_before, "the session is untouched by the refusal");
  const std::string err = f.eng.last_error();
  check(err.find("row 64") != std::string::npos && err.find("key 65") != std::string::npos,
        "the error names the row and key: " + err);
  check(err.find("multiple of 64") != std::string::npos,
        "and says how to make the request representable: " + err);

  // The override was consumed by the refused call: the same session now runs
  // the same prompt causally and succeeds.
  fake_bm::launches.clear();
  check(s->prefill(prompt.data(), n, nullptr, nullptr, 0),
        "the same prompt then runs under the default causal mask");
  auto masked = fake_bm::masked_prefills();
  check(!masked.empty(), "the causal prefill launched the masked FA graph");
  if (!masked.empty()) {
    bool all_causal = true;
    for (int r = 0; r < 64; r++)
      if (!row_is_causal(masked.back()->mask_visible[r], r, 64)) all_causal = false;
    check(all_causal, "the refusal consumed the override; the retry is causal");
  }
}

// --- 16: R1 -- a representable matrix reaches the prefill graph AND the tail
// A causal matrix over a prompt longer than the alignment is fully
// representable (every row only asks for keys at or before itself), so it must
// be applied to the prefill graph and to every replayed row -- not dropped.
// This is the positive half of 15: the fix must not narrow the contract into
// "long prompts cannot be masked at all".
void test_a_representable_matrix_reaches_the_replay_tail() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  const int n = 100;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);
  auto s = f.eng.new_session();

  // Causal, but with row 3 widened to see key 10 -- still inside the prefill
  // graph's [0, 64) window, so it is representable and must be applied.
  auto m = causal_matrix(n);
  m[3 * static_cast<size_t>(n) + 10] = 1;
  check(s->set_prefill_visibility(m.data(), n), "a causal n x n matrix is accepted");
  fake_bm::launches.clear();
  check(s->prefill(prompt.data(), n, nullptr, nullptr, 0),
        "a prompt longer than the alignment runs when its matrix is representable");
  auto masked = fake_bm::masked_prefills();
  check(!masked.empty(), "the prefill graph took the mask");
  if (!masked.empty()) {
    check(masked.back()->mask_dims == std::vector<int>({1, 1, 64, 64}),
          "the chunk's own 64x64 window is what the graph is given");
    check(!masked.back()->mask_visible.empty() && masked.back()->mask_visible[3][10],
          "the caller's widened row reached the prefill graph");
  }

  // Every replayed row (64..99) must get the caller's row, mapped onto the
  // decode graph's OWN layout: lanes [0, s) are the past-KV history this row
  // may attend and the LAST lane is the current token itself -- not lane s. A
  // causal caller row therefore shows history [0, s) plus its own lane, so the
  // visible count over the whole mask is s + 1.
  std::vector<int> visible_per_row;
  std::vector<bool> self_lane;
  for (const auto& l : fake_bm::launches) {
    if (l.net != "block_cache_3" || !l.has_mask || l.mask_visible.empty()) continue;
    int visible = 0;
    for (auto v : l.mask_visible[0]) visible += v ? 1 : 0;
    visible_per_row.push_back(visible);
    self_lane.push_back(l.mask_visible[0].back() != 0);
  }
  check(static_cast<int>(visible_per_row.size()) == n - 64,
        "one masked decode per replayed row (" + std::to_string(visible_per_row.size()) +
            " of " + std::to_string(n - 64) + ")");
  bool tail_used_caller_rows = true;
  for (size_t i = 0; i < visible_per_row.size(); i++)
    if (visible_per_row[i] != 64 + static_cast<int>(i) + 1) tail_used_caller_rows = false;
  check(tail_used_caller_rows,
        "each replayed row shows exactly its causal history plus its own lane");
  bool self_seen = true;
  for (size_t i = 0; i < self_lane.size(); i++)
    if (!self_lane[i]) self_seen = false;
  check(self_seen, "a causal caller row makes the current token visible in the last lane");
}

// --- 16b: R1 -- the current token lives in the LAST lane, not lane cur_pos
// The decode graph's mask is [history positions | current token]: `win` lanes
// for the past KV it takes as history_k/history_v and one extra lane at the end
// for the token this call embeds. The engine used to map logical key c to lane
// c, so the caller's decision about the current token landed on history slot
// `cur_pos` instead -- a row that hid itself still saw itself, and a row that
// showed itself exposed a history position it never asked for.
//
// This is the reviewer's probe kept as a regression: flip ONLY row 64's own
// entry over a legitimate 100-token prompt and require the last lane to follow
// it while history lane 64 stays hidden both times.
void test_the_replayed_rows_own_slot_is_the_last_mask_lane() {
  constexpr int n = 100;
  constexpr int first_replay = 64;
  std::vector<int> tokens(static_cast<size_t>(n), 4);

  for (int self : {0, 1}) {
    fake_bm::reset();
    Fixture fixture;
    if (!load_masked(&fixture)) { check(false, "masked model loads"); return; }
    auto session = fixture.eng.new_session();
    auto matrix = causal_matrix(n);
    matrix[static_cast<size_t>(first_replay) * n + first_replay] =
        static_cast<unsigned char>(self);
    check(session->set_prefill_visibility(matrix.data(), n),
          "the caller installs a prompt-sized matrix");
    fake_bm::launches.clear();
    check(session->prefill(tokens.data(), n, nullptr, nullptr, 0),
          "a legitimate 100-token prompt prefills");

    const fake_bm::Launch* call = nullptr;
    for (const auto& l : fake_bm::launches) {
      if (l.net == "block_cache_3" && l.has_mask && !l.mask_visible.empty()) {
        call = &l;
        break;
      }
    }
    check(call != nullptr, "the first replayed row launched the decode FA graph");
    if (!call) continue;
    const std::vector<unsigned char>& lanes = call->mask_visible[0];
    const bool history = lanes[static_cast<size_t>(first_replay)] != 0;
    const bool current = lanes.back() != 0;
    check(!history, std::string("history lane ") + std::to_string(first_replay) +
                        " stays hidden (logical_self=" + std::to_string(self) + ")");
    check(static_cast<int>(current) == self,
          std::string("the LAST lane carries the caller's current-token choice: "
                      "logical_self=") + std::to_string(self) + ", last lane=" +
              std::to_string(static_cast<int>(current)));
  }
}

// --- 17: R2 -- the matrix is sized to the PROMPT, and a mismatch says so
// set_prefill_visibility() used to validate against the alignment-derived
// chunk length inside prefill(), so a caller that passed the whole prompt's
// n x n matrix -- the only size it can know -- got "does not match this chunk
// length" naming an internal quantity it never chose. A matrix that really is
// the wrong size must still be refused, but with both numbers.
void test_a_matrix_is_sized_to_the_prompt_not_to_a_chunk() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  const int n = 65;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);
  auto s = f.eng.new_session();

  // 65 x 65 -- the prompt's size. The engine's aligned head is 64, so the old
  // code refused this outright.
  auto m = causal_matrix(n);
  check(s->set_prefill_visibility(m.data(), n),
        "the prompt-sized matrix is accepted at install time");
  check(s->prefill(prompt.data(), n, nullptr, nullptr, 0),
        "and the prompt runs: the matrix is not required to match the 64-row chunk");

  // A genuinely wrong size is refused with both numbers in the message.
  auto s2 = f.eng.new_session();
  auto wrong = causal_matrix(32);
  check(s2->set_prefill_visibility(wrong.data(), 32), "a 32x32 matrix installs");
  check(!s2->prefill(prompt.data(), n, nullptr, nullptr, 0),
        "but a 65-token prompt refuses it");
  const std::string err = f.eng.last_error();
  check(err.find("32") != std::string::npos && err.find("65") != std::string::npos,
        "the error names both the matrix size and the prompt length: " + err);
  check(!f.eng.fault(), "and it is a caller error");
  check(s2->token_len() == 0, "the session state is untouched");
}

// --- 18: R3 -- the C entry validates size and never throws std::bad_alloc
// c_api.cpp's header says errors come back as return codes and nothing throws
// across the boundary. set_prefill_visibility allocated rows*rows bytes (twice)
// with no bound and no try/catch, so a large `rows` from a ctypes caller
// escaped as a C++ exception instead of -1 + last_error.
void test_a_huge_matrix_is_refused_without_throwing() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  auto s = f.eng.new_session();

  // A pointer that is never dereferenced: the bound check runs first, so a
  // caller passing a wild buffer for an impossible size is safe too.
  const unsigned char dummy = 0;
  bool threw = false;
  bool accepted = false;
  try {
    accepted = s->set_prefill_visibility(&dummy, 2000000);
  } catch (...) {
    threw = true;
  }
  check(!threw, "a 2,000,000-row matrix does not throw out of the entry point");
  check(!accepted, "and it is refused");
  check(!f.eng.last_error().empty(), "with a message: " + f.eng.last_error());
  check(f.eng.last_error().find("2000000") != std::string::npos,
        "naming the size it was given: " + f.eng.last_error());

  // The refusal left the session usable and with no pending override.
  const int prompt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  fake_bm::launches.clear();
  check(s->prefill(prompt, 8, nullptr, nullptr, 0),
        "the session still prefills after the refused installation");
  auto masked = fake_bm::masked_prefills();
  if (!masked.empty()) {
    bool all_causal = true;
    for (int r = 0; r < 8; r++)
      if (!row_is_causal(masked.back()->mask_visible[r], r, 8)) all_causal = false;
    check(all_causal, "the refused installation left no mask behind");
  }
}

// --- 19: R4 -- a failed KV-tail clear stops the inference and latches fault
// zero_tail() dropped bm_memset_device_ext's return code while zero() checked
// it. The tail clear exists so a mask override cannot read a previous
// session's KV; if it fails silently the inference continues and reads exactly
// the stale slots the clear was there to remove.
void test_a_failed_tail_clear_stops_the_inference() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  const int n = 64;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);

  auto s = f.eng.new_session();
  // A pending override makes this prefill clear the FA buffers twice over: the
  // whole-buffer reset inside activate() (which goes through the already
  // hardened zero()), and then the KV *tail* past [0, L) through zero_tail().
  // The tail is the path that dropped its return code, so target that one
  // exactly: run the clear working, find the memset that landed past the end of
  // the rows this prompt writes, and make that one fail on a fresh engine.
  auto wide = wide_matrix(n);
  check(s->set_prefill_visibility(wide.data(), n), "a session installs an override");
  const StateAddrs a = state_addrs(f.eng);
  fake_bm::memsets.clear();
  check(s->prefill(prompt.data(), n, nullptr, nullptr, 0),
        "control: the masked prefill succeeds when every clear works");
  check(!f.eng.fault(), "control: and leaves no fault");

  // A whole-buffer clear starts at the state buffer's base; a tail clear starts
  // somewhere inside it. That offset is the only thing that distinguishes them.
  int tail_at = -1;
  for (size_t i = 0; i < fake_bm::memsets.size(); i++) {
    const auto& m = fake_bm::memsets[i];
    const bool in_fa_k = m.addr > a.fa_k && m.addr < a.fa_k + a.fa_k_size;
    const bool in_fa_v = m.addr > a.fa_v && m.addr < a.fa_v + a.fa_v_size;
    if (in_fa_k || in_fa_v) tail_at = static_cast<int>(i);
  }
  check(tail_at >= 0,
        "the masked prefill cleared a KV tail (" + std::to_string(tail_at) +
            " of " + std::to_string(fake_bm::memsets.size()) + " memsets)");

  // Now the real run on a fresh engine, failing exactly that clear.
  Fixture g;
  if (!load_masked(&g)) { check(false, "masked model loads (failure run)"); return; }
  auto bad = g.eng.new_session();
  check(bad->set_prefill_visibility(wide.data(), n), "a session installs an override");
  fake_bm::launches.clear();
  fake_bm::fail_memset_after = tail_at;
  check(!bad->prefill(prompt.data(), n, nullptr, nullptr, 0),
        "the prefill fails when the KV-tail clear fails");
  check(g.eng.fault(), "the failed tail clear latches fault, as zero() already does");
  check(g.eng.last_error().find("memset") != std::string::npos,
        "the error names the memset that failed: " + g.eng.last_error());
  // The tail clear sits before the block layers, so nothing computed the
  // prompt's hidden states on numbers the failed clear was meant to remove.
  check(fake_bm::launches_of("block_0") == 0,
        "no block layer ran after the failed clear");
  check(fake_bm::launches_of("block_cache_0") == 0, "and no decode layer either");

  // Nothing may run afterwards: a faulted engine refuses work rather than
  // answering from KV it failed to clear.
  check(bad->decode() < 0, "decode is refused after the fault");
  check(!bad->prefill(prompt.data(), n, nullptr, nullptr, 0),
        "and so is another prefill");
}

// --- 19b: R4 -- the FIRST device error survives later refusals
// The first failure says what broke ("memset of the KV tail failed"). Every
// call after it short-circuits on `fault`, and those refusals used to overwrite
// `last_error` with the generic "NPU fault earlier in this process", so the
// cause was gone by the time anyone looked. A worker that retried, or a
// diagnostic that polled, saw only the generic message.
void test_the_first_device_error_survives_later_refusals() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  const int n = 64;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);

  // Locate the KV-tail clear the same way 19 does: the memset that starts
  // inside an FA state buffer rather than at its base.
  auto probe = f.eng.new_session();
  auto wide = wide_matrix(n);
  const StateAddrs a = state_addrs(f.eng);
  check(probe->set_prefill_visibility(wide.data(), n), "a session installs an override");
  fake_bm::memsets.clear();
  check(probe->prefill(prompt.data(), n, nullptr, nullptr, 0), "control prefill runs");
  int tail_at = -1;
  for (size_t i = 0; i < fake_bm::memsets.size(); i++) {
    const auto& m = fake_bm::memsets[i];
    if ((m.addr > a.fa_k && m.addr < a.fa_k + a.fa_k_size) ||
        (m.addr > a.fa_v && m.addr < a.fa_v + a.fa_v_size)) {
      tail_at = static_cast<int>(i);
    }
  }
  check(tail_at >= 0, "the control run cleared a KV tail");

  Fixture g;
  if (!load_masked(&g)) { check(false, "masked model loads (failure run)"); return; }
  auto bad = g.eng.new_session();
  check(bad->set_prefill_visibility(wide.data(), n),
        "the failing session installs an override");
  fake_bm::fail_memset_after = tail_at;
  check(!bad->prefill(prompt.data(), n, nullptr, nullptr, 0), "the prefill fails");
  check(g.eng.fault(), "and the engine is faulted");

  const std::string first = g.eng.last_error();
  check(first.find("memset") != std::string::npos,
        "the first failure names the KV-tail memset: " + first);

  // Drive several more refusals through the public surface.
  check(bad->decode() < 0, "decode is refused");
  check(g.eng.last_error() == first,
        "a refused decode still reports the first cause, got: " + g.eng.last_error());
  check(!bad->prefill(prompt.data(), n, nullptr, nullptr, 0), "prefill is refused");
  check(g.eng.last_error() == first,
        "a refused prefill still reports the first cause, got: " + g.eng.last_error());
  check(bad->token_len() == 0, "and the session still reports its real length");
  check(g.eng.last_error() == first,
        "reading session state does not disturb the cause, got: " + g.eng.last_error());
  check(g.eng.last_error().find("NPU fault") != std::string::npos,
        "the message still identifies itself as an NPU fault: " + g.eng.last_error());
}

// --- 19c: R3 -- a matrix the next prefill could never use costs no allocation
// set_prefill_visibility() bounded `rows` by seq_len alone, but a masked
// prefill also has to fit one graph chunk (max_input). A caller could therefore
// allocate a large matrix that prefill() then refused -- and that allocation is
// exactly the step that can throw std::bad_alloc out of the extern "C" entry.
// Both limits now apply before a byte is reserved, and a refused installation
// leaves whatever was already pending untouched.
void test_a_matrix_larger_than_one_chunk_is_refused_before_allocating() {
  Fixture f;
  if (!load_masked_wide(&f)) { check(false, "wide masked model loads"); return; }
  const int chunk = f.eng.max_input_length();
  const int ctx = f.eng.context_length() - 1;
  check(chunk < ctx, "the wide fixture separates the two bounds: chunk=" +
                         std::to_string(chunk) + " ctx=" + std::to_string(ctx));
  const int max_rows = std::min(chunk, ctx);
  check(max_rows == chunk,
        "the tighter bound is the per-chunk width (" + std::to_string(max_rows) + ")");

  // A pointer that must never be dereferenced: the bound is checked first.
  const unsigned char dummy = 0;
  auto s = f.eng.new_session();
  bool threw = false;
  bool accepted = true;
  try {
    accepted = s->set_prefill_visibility(&dummy, max_rows + 1);
  } catch (...) {
    threw = true;
  }
  check(!threw, "a matrix past one chunk does not throw");
  check(!accepted, "it is refused");
  check(f.eng.last_error().find(std::to_string(max_rows)) != std::string::npos,
        "the error names the real per-chunk limit: " + f.eng.last_error());

  // Same answer for an absurd size, still without touching the pointer.
  check(!s->set_prefill_visibility(&dummy, 2000000), "a 2,000,000-row matrix is refused");
  check(f.eng.last_error().find("2000000") != std::string::npos,
        "and is named back: " + f.eng.last_error());

  // A refused installation must not disturb a matrix that was already pending:
  // the next prefill still runs the caller's structure.
  auto good = causal_matrix(max_rows);
  good[3 * static_cast<size_t>(max_rows) + 10] = 1;  // a widened row
  check(s->set_prefill_visibility(good.data(), max_rows), "a usable matrix installs");
  check(!s->set_prefill_visibility(&dummy, 2000000), "then a refused one");
  std::vector<int> prompt(static_cast<size_t>(max_rows), 4);
  fake_bm::launches.clear();
  check(s->prefill(prompt.data(), max_rows, nullptr, nullptr, 0),
        "the prefill still runs with the matrix that was pending");
  auto masked = fake_bm::masked_prefills();
  check(!masked.empty(), "the prefill graph took the mask");
  if (!masked.empty() && !masked.back()->mask_visible.empty())
    check(masked.back()->mask_visible[3][10],
          "the pending matrix -- not a cleared one -- reached the graph");
}

// --- 20: R5 -- the FA clear is for the next prefill, not for the session
// `mask_override_session` was set once and never cleared, so a session that
// used an override even once paid a full 2.50 GiB FA memset (44 ms on the
// board) on every later plain prefill. The header promises the override
// affects the next prefill only.
void test_the_fa_clear_follows_the_override_not_the_session() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  const StateAddrs a = state_addrs(f.eng);
  const int n = 64;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);
  auto s = f.eng.new_session();

  auto wide = wide_matrix(n);
  check(s->set_prefill_visibility(wide.data(), n), "a session installs an override");
  fake_bm::memsets.clear();
  check(s->prefill(prompt.data(), n, nullptr, nullptr, 0), "the masked prefill runs");
  check(fake_bm::memsets_of(a.fa_k) > 0,
        "carrying a mask clears the FA K buffer (" +
            std::to_string(fake_bm::memsets_of(a.fa_k)) + " clears)");

  // Same session, no new override: back to the cheap path.
  fake_bm::memsets.clear();
  check(s->prefill(prompt.data(), n, nullptr, nullptr, 0),
        "the same session prefills again, causally");
  check(fake_bm::memsets_of(a.fa_k) == 0,
        "a later plain prefill does not clear FA K (" +
            std::to_string(fake_bm::memsets_of(a.fa_k)) + " clears) -- the flag is "
            "one-shot, not sticky");
  check(fake_bm::memsets_of(a.fa_v) == 0,
        "nor FA V (" + std::to_string(fake_bm::memsets_of(a.fa_v)) + " clears)");

  // Abandoning an override gives the cheap path back too.
  check(s->set_prefill_visibility(wide.data(), n), "install an override");
  check(s->set_prefill_visibility(nullptr, 0), "and cancel it");
  fake_bm::memsets.clear();
  check(s->prefill(prompt.data(), n, nullptr, nullptr, 0), "the cancelled prefill runs");
  check(fake_bm::memsets_of(a.fa_k) == 0,
        "a cancelled override costs no FA clear (" +
            std::to_string(fake_bm::memsets_of(a.fa_k)) + " clears)");
}

// --- 21: R5 -- state that is still live keeps the clear it needs
// The one-shot flag must not be read as "never clear FA again": a session that
// holds real KV and is restored from a snapshot still has to clear the slots
// past the snapshot, or the longer previous session's KV shows through.
void test_a_restore_still_clears_state_a_session_holds() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }
  const StateAddrs a = state_addrs(f.eng);
  const int n = 64;
  std::vector<int> prompt(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) prompt[static_cast<size_t>(i)] = 1 + (i % 7);

  auto s = f.eng.new_session();
  auto wide = wide_matrix(n);
  check(s->set_prefill_visibility(wide.data(), n), "the session installs an override");
  check(s->prefill(prompt.data(), n, nullptr, nullptr, 0), "the masked prefill runs");
  void* snap = s->snapshot();
  check(snap != nullptr, "a snapshot of the masked prefill is taken");

  fake_bm::memsets.clear();
  check(s->restore(snap), "the snapshot restores");
  check(fake_bm::memsets_of(a.fa_k) > 0,
        "a restore clears FA K regardless of any override flag (" +
            std::to_string(fake_bm::memsets_of(a.fa_k)) + " clears)");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc > 1) g_model = argv[1];
  fake_bm::reset();

  test_decode_submits_layers_then_syncs_once();
  test_lm_head_runs_after_a_boundary();
  test_decode_returns_quiescent();
  test_conv_state_not_copied_when_in_place();
  test_conv_state_copied_when_not_in_place();
  test_rec_state_output_still_copied();
  test_failed_launch_sets_fault();
  test_failed_deferred_sync_sets_fault();
  test_prefill_launches_are_synchronous();
  test_two_sessions_interleaved();
  test_restore_then_extend_continues_the_snapshot();
  test_out_of_range_token_is_rejected_before_any_launch();
  test_snapshot_keeps_the_pending_token();
  test_decode_rejects_a_missing_last_token();
  test_fresh_prefill_leaves_fa_state_alone();
  test_load_and_restore_still_clear_state();
  test_park_unpark_keeps_kv_across_resident_switch();

  // A one-shot prefill mask override belongs to one prefill of one session.
  test_visibility_is_consumed_by_the_next_prefill_only();
  test_visibility_does_not_leak_to_another_session();
  test_visibility_is_cleared_when_a_prompt_is_rejected();
  test_a_plain_decode_does_not_carry_another_sessions_override();
  test_visibility_is_released_with_its_session();
  test_a_mask_override_does_not_make_every_later_prefill_clear_fa();

  // MYS-3193 R1-R5: what the mask contract can promise, and what it costs.
  test_a_tail_row_that_cannot_see_its_block_is_refused();
  test_a_representable_matrix_reaches_the_replay_tail();
  test_the_replayed_rows_own_slot_is_the_last_mask_lane();
  test_a_matrix_is_sized_to_the_prompt_not_to_a_chunk();
  test_a_huge_matrix_is_refused_without_throwing();
  test_a_failed_tail_clear_stops_the_inference();
  test_the_first_device_error_survives_later_refusals();
  test_a_matrix_larger_than_one_chunk_is_refused_before_allocating();
  test_the_fa_clear_follows_the_override_not_the_session();
  test_a_restore_still_clears_state_a_session_holds();

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
