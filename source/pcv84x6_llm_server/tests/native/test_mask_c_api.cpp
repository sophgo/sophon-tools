// The C entry's low-memory contract, tested through the real extern "C" symbol
// rather than through the C++ method behind it.
//
// MYS-3194 review round 2 left one item open: llm_session_set_prefill_visibility
// had to return -1 with a usable message even when allocation keeps failing.
// The setter already caught std::bad_alloc for the matrix copy, but everything
// that happened *after* the catch still built std::strings -- the diagnostic
// itself, the Engine::last_error() copy the C entry read, and c_api's
// g_last_error assignment. Each of those allocates, so under real memory
// pressure the "handled" failure threw std::bad_alloc out of an extern "C"
// function, which is std::terminate, not -1.
//
// This binary counts every operator new in the process and can be told to fail
// them. That makes "the failure path allocates nothing" an observation of the
// linked engine, not a reading of its source: with allocations failing, the
// call either returns -1 and a message, or the test dies.
//
// Build/run: tests/native/run_tests.sh
#include "llm_engine.h"

#include "fake_bm.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Allocation counter / failure injector.
//
// A budget of N lets N allocations through and fails every one after it, which
// is how "the per-row copy fails halfway" is reached on purpose: flat succeeds,
// resize or the inner assigns do not. Armed only around the call under test,
// and always on the calling thread, so building the test's own strings and
// vectors after the call is unaffected.
namespace alloc_probe {

inline thread_local bool armed = false;
inline thread_local long remaining = 0;  // allocations still allowed while armed
inline thread_local long attempts = 0;
inline thread_local long failed = 0;

inline void arm(long allow) {
  armed = true;
  remaining = allow;
  attempts = 0;
  failed = 0;
}
inline void disarm() { armed = false; }

}  // namespace alloc_probe

namespace {

// Replace the global allocation functions so the injector sees every
// allocation the engine makes, including the ones inside libstdc++'s vectors
// and strings. Sized/aligned and nothrow forms included: a partly replaced set
// is how a test ends up measuring only some of the allocations it claims to.
void* probe_alloc(std::size_t n) {
  if (alloc_probe::armed) {
    alloc_probe::attempts++;
    if (alloc_probe::remaining <= 0) {
      alloc_probe::failed++;
      throw std::bad_alloc();
    }
    alloc_probe::remaining--;
  }
  void* p = std::malloc(n ? n : 1);
  if (!p) throw std::bad_alloc();
  return p;
}

}  // namespace

void* operator new(std::size_t n) { return probe_alloc(n); }
void* operator new[](std::size_t n) { return probe_alloc(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
  try {
    return probe_alloc(n);
  } catch (...) {
    return nullptr;
  }
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
  try {
    return probe_alloc(n);
  } catch (...) {
    return nullptr;
  }
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

// The C ABI is what a ctypes worker actually calls, and there is no header for
// it, so the declarations live here -- spelled exactly as c_api.cpp defines
// them. A signature drift breaks the link, which is the point.
extern "C" {
void* llm_tokenizer_load(const char* path, const char** err);
void* llm_session_new(void* eng, const char** err);
void llm_session_free(void* sess);
int llm_session_set_prefill_visibility(void* eng, void* sess,
                                       const unsigned char* visible, int rows,
                                       const char** err);
int llm_session_prefill(void* eng, void* sess, const int* tokens, int n,
                        const int* pos3, int n_images, const int* offsets,
                        const int* patches, const float* const* pixels,
                        const int* const* pos_ids, const int* const* pos_idx,
                        const float* const* pos_weight, const char** err);
int llm_session_token_len(void* sess);
const char* llm_last_error();
}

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

// seq=256 against max_input=512, so prefill_mask_rows() = min(512, 255) = 255:
// a 64-row matrix is inside the bound and reaches the allocation under test.
bool load_masked(Fixture* f) {
  fake_bm::build("q", /*linear_inplace=*/true, /*hidden=*/16, /*seq=*/256,
                 /*prefill_mask=*/true);
  f->loaded = f->eng.load(g_model, 0);
  if (!f->loaded) std::fprintf(stderr, "load failed: %s\n", f->eng.last_error().c_str());
  return f->loaded;
}

// Row-major n x n, non-zero = visible: row r sees keys [0, r].
std::vector<unsigned char> causal_matrix(int n) {
  std::vector<unsigned char> m(static_cast<size_t>(n) * n, 0);
  for (int r = 0; r < n; r++)
    for (int c = 0; c <= r; c++) m[static_cast<size_t>(r) * n + c] = 1;
  return m;
}

std::vector<int> prompt_of(int n) {
  std::vector<int> p(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) p[static_cast<size_t>(i)] = 1 + (i % 7);
  return p;
}

// The mask the prefill graph was actually handed, or nullptr.
const std::vector<unsigned char>* last_prefill_row(int r) {
  auto masked = fake_bm::masked_prefills();
  if (masked.empty()) return nullptr;
  const auto& rows = masked.back()->mask_visible;
  if (r < 0 || r >= static_cast<int>(rows.size())) return nullptr;
  return &rows[static_cast<size_t>(r)];
}

// --- 22: the C entry returns -1 and a message with every allocation failing
// The whole point of the card: a caller out of memory gets -1 plus text, never
// an exception. Before this change the diagnostic, the engine's last_error()
// copy and c_api's g_last_error all allocated, so the "handled" bad_alloc
// escaped the extern "C" entry.
void test_the_c_entry_answers_when_no_allocation_can_succeed() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }

  const char* err = nullptr;
  void* sess = llm_session_new(&f.eng, &err);
  check(sess != nullptr, "llm_session_new returns a session");
  if (!sess) return;

  const int n = 64;
  auto m = causal_matrix(n);

  // Control: with the heap available the same call succeeds, so a -1 below is
  // the injected failure and not a bad request.
  err = nullptr;
  check(llm_session_set_prefill_visibility(&f.eng, sess, m.data(), n, &err) == 0,
        "control: the same 64x64 matrix installs when allocation works");
  check(err == nullptr, "control: and reports no error");

  // Fail every allocation, then call the real entry point.
  err = nullptr;
  alloc_probe::arm(/*allow=*/0);
  const int rc = llm_session_set_prefill_visibility(&f.eng, sess, m.data(), n, &err);
  const long attempted = alloc_probe::attempts;
  const long failed = alloc_probe::failed;
  alloc_probe::disarm();

  check(rc == -1, "with no allocatable memory the entry returns -1, got " +
                      std::to_string(rc));
  check(attempted > 0, "the call did reach an allocation (" +
                           std::to_string(attempted) + " attempts)");
  check(failed == attempted,
        "every attempt failed, so the failure path really ran out of memory (" +
            std::to_string(failed) + "/" + std::to_string(attempted) + ")");
  check(err != nullptr, "and an error string is handed back");
  const std::string text = err ? err : "";
  check(!text.empty(), "the message is not empty");
  check(text.find("64x64") != std::string::npos,
        "it names the matrix it could not hold: " + text);
  check(text.find("out of memory") != std::string::npos,
        "and says what went wrong: " + text);
  check(text.find("unchanged") != std::string::npos,
        "and what it left alone: " + text);
  check(!f.eng.fault(),
        "running out of host memory is a caller-visible refusal, not an NPU fault");
  check(llm_session_token_len(sess) == 0, "the session state is untouched");

  // Repeated attempts keep answering instead of degrading: "allocation keeps
  // failing" is a loop in a caller, not a single call.
  bool all_minus_one = true;
  bool all_have_text = true;
  for (int i = 0; i < 5; i++) {
    err = nullptr;
    alloc_probe::arm(0);
    const int r = llm_session_set_prefill_visibility(&f.eng, sess, m.data(), n, &err);
    alloc_probe::disarm();
    if (r != -1) all_minus_one = false;
    if (!err || !*err) all_have_text = false;
  }
  check(all_minus_one, "five consecutive out-of-memory attempts all return -1");
  check(all_have_text, "and each still hands back a message");

  // A caller that passes no err pointer must not be crashed either.
  alloc_probe::arm(0);
  const int rc_no_err = llm_session_set_prefill_visibility(&f.eng, sess, m.data(), n, nullptr);
  alloc_probe::disarm();
  check(rc_no_err == -1, "the same call with err == NULL returns -1");

  llm_session_free(sess);
}

// --- 23: every place the matrix copy can fail is covered
// flat.assign() is one allocation, per_row.resize() another, and then one per
// row. A budget that fails at different points walks all three, which is what
// "the per-row copy fails in the middle of the outer assign" means in practice.
void test_the_failure_is_handled_at_every_allocation_in_the_copy() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }

  const char* err = nullptr;
  void* sess = llm_session_new(&f.eng, &err);
  if (!sess) { check(false, "llm_session_new returns a session"); return; }

  const int n = 64;
  auto m = causal_matrix(n);

  for (long budget = 0; budget <= 4; budget++) {
    err = nullptr;
    alloc_probe::arm(budget);
    const int rc = llm_session_set_prefill_visibility(&f.eng, sess, m.data(), n, &err);
    const long failed = alloc_probe::failed;
    alloc_probe::disarm();
    const std::string where = " (budget " + std::to_string(budget) +
                              ", " + std::to_string(failed) + " allocations failed)";
    check(rc == -1, "budget " + std::to_string(budget) + ": returns -1" + where);
    check(err != nullptr && *err != '\0',
          "budget " + std::to_string(budget) + ": still reports why" + where);
  }

  // And the session is still perfectly usable afterwards.
  auto prompt = prompt_of(n);
  fake_bm::launches.clear();
  check(llm_session_prefill(&f.eng, sess, prompt.data(), n, nullptr, 0, nullptr,
                            nullptr, nullptr, nullptr, nullptr, nullptr, &err) == 0,
        "the session prefills normally after all those refusals");
  llm_session_free(sess);
}

// --- 24: a refused installation leaves the pending matrix usable
// The card asks that the matrix already installed keep working. It is installed
// by the C entry, the next install fails for lack of memory, and the prefill
// that follows must still apply the FIRST matrix -- read out of the lanes the
// fake graph was handed, not out of the engine's bookkeeping.
void test_a_failed_install_keeps_the_matrix_that_was_already_pending() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }

  const char* err = nullptr;
  void* sess = llm_session_new(&f.eng, &err);
  if (!sess) { check(false, "llm_session_new returns a session"); return; }

  const int n = 64;
  auto m = causal_matrix(n);
  // A cell no causal mask could produce: row 3 seeing key 10 is causal, but row
  // 3 seeing key 40 is not. The whole 64-row prompt fits the prefill graph, so
  // it is representable and must arrive at the graph.
  m[3 * static_cast<size_t>(n) + 40] = 1;
  check(llm_session_set_prefill_visibility(&f.eng, sess, m.data(), n, &err) == 0,
        "a usable matrix installs through the C entry");

  // Now fail the replacement.
  alloc_probe::arm(0);
  const int rc = llm_session_set_prefill_visibility(&f.eng, sess, m.data(), n, &err);
  alloc_probe::disarm();
  check(rc == -1, "the replacement is refused for lack of memory");

  // The one-shot override is still the first matrix, so this prefill uses it.
  auto prompt = prompt_of(n);
  fake_bm::launches.clear();
  check(llm_session_prefill(&f.eng, sess, prompt.data(), n, nullptr, 0, nullptr,
                            nullptr, nullptr, nullptr, nullptr, nullptr, &err) == 0,
        "the prompt still runs on the matrix that survived");
  const auto* row3 = last_prefill_row(3);
  check(row3 != nullptr, "the prefill graph was handed a mask");
  if (row3) {
    check((*row3)[40] != 0,
          "row 3 still sees key 40: the pending matrix was not lost to the refusal");
    check((*row3)[41] == 0, "and still hides key 41, so the matrix is the caller's");
  }
  llm_session_free(sess);
}

// --- 25: the returned message outlives the engine's own buffer
// A direct C++ session refusal changes the engine diagnostic without publishing
// a new C error. The original C pointer must still describe the first failure.
void test_the_error_text_a_caller_holds_is_not_the_engines_buffer() {
  Fixture f;
  if (!load_masked(&f)) { check(false, "masked model loads"); return; }

  const char* err = nullptr;
  void* sess = llm_session_new(&f.eng, &err);
  if (!sess) { check(false, "llm_session_new returns a session"); return; }

  const int n = 64;
  auto m = causal_matrix(n);
  alloc_probe::arm(0);
  llm_session_set_prefill_visibility(&f.eng, sess, m.data(), n, &err);
  alloc_probe::disarm();
  check(err != nullptr, "the out-of-memory call handed back a message");
  if (!err) { llm_session_free(sess); return; }
  const char* held = err;
  const std::string expected = held;

  // Change only the engine diagnostic. No new C error has been published.
  const unsigned char dummy = 0;
  auto* session = static_cast<cv84x6::Session*>(sess);
  check(!session->set_prefill_visibility(&dummy, 2000000), "oversize refused");
  check(f.eng.last_error().find("2000000") != std::string::npos, "engine error changed");
  check(expected == held && held == llm_last_error(), "C error pointer still holds its text");

  llm_session_free(sess);
}

void test_long_tokenizer_diagnostic() {
  std::string path = "/unused-mys3195/";
  for (int i = 0; i < 12; ++i) path += std::string(97, 'a') + u8"模/";
  path += "tokenizer.json";
  const char* err = nullptr;
  check(!llm_tokenizer_load(path.c_str(), &err), "missing tokenizer refused");
  check(err && "cannot open " + path == err, "complete long UTF-8 tokenizer diagnostic");
}

void test_validation_without_memory(bool masked) {
  Fixture f;
  fake_bm::build("q", true, 16, 256, masked);
  if (!f.eng.load(g_model, 0)) { check(false, "model loads"); return; }
  auto session = f.eng.new_session();
  if (!session) { check(false, "session created"); return; }
  const unsigned char dummy = 0;
  auto refuse = [&](const unsigned char* matrix, int rows, const char* reason) {
    const char* err = nullptr;
    alloc_probe::arm(0);
    int rc = llm_session_set_prefill_visibility(&f.eng, session.get(), matrix, rows, &err);
    alloc_probe::disarm();
    check(rc == -1 && err && std::strstr(err, reason), reason);
  };
  if (masked) {
    refuse(nullptr, 1, "null matrix");
    refuse(&dummy, 256, "256x256, but a masked prefill is a single chunk of at most 255");
  } else {
    refuse(&dummy, 1, "prefill graphs take no mask");
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc > 1) g_model = argv[1];
  fake_bm::reset();

  test_long_tokenizer_diagnostic();
  test_validation_without_memory(true);
  test_validation_without_memory(false);
  test_the_c_entry_answers_when_no_allocation_can_succeed();
  test_the_failure_is_handled_at_every_allocation_in_the_copy();
  test_a_failed_install_keeps_the_matrix_that_was_already_pending();
  test_the_error_text_a_caller_holds_is_not_the_engines_buffer();

  for (auto* n : fake_bm::nets) delete n;
  fake_bm::nets.clear();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
