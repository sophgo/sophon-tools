#pragma once

#include <cmath>
#include <vector>

namespace cv84x6::shifted {

struct PfChunk {
  int valid_L = 0;
  int pad_L = 0;
};

inline double pf_chunk_cost_ms(int valid_L, int pad_L) {
  const double act_exp = 256.0 * (1.0 - std::pow(248.0 / 256.0, double(valid_L)));
  const double moe_ms = 4.3 * act_exp;
  const double fixed_ms = 35.0;
  const double non_moe_ms = 0.52 * double(pad_L);
  const double pad_ov_ms = (pad_L > valid_L) ? 45.0 : 0.0;
  return moe_ms + fixed_ms + non_moe_ms + pad_ov_ms;
}

// Qwen3.6 and MiniCPM use the same calibrated cost and padding margin.
// The caller owns the causal/masked attention inventory and its feasibility test.
template <class Feasible>
std::vector<PfChunk> plan_chunks(const std::vector<int>& pf_lens, int total_count,
                                 int start_pos, bool can_pad, Feasible chunk_feasible) {
  std::vector<PfChunk> plan;
  if (pf_lens.empty() || pf_lens.front() <= 0 || total_count < pf_lens.front()) return plan;
  const int min_L = pf_lens.front();
  const int max_L = pf_lens.back();
  int cur_pos = start_pos;
  int rem = total_count;
  while (rem >= max_L && chunk_feasible(cur_pos, max_L, max_L)) {
    plan.push_back(PfChunk{max_L, max_L});
    cur_pos += max_L;
    rem -= max_L;
  }

  const int aligned = (rem / min_L) * min_L;
  if (aligned < min_L) return plan;

  auto greedy = [&]() {
    while (rem >= min_L) {
      int chosen = 0;
      for (auto it = pf_lens.rbegin(); it != pf_lens.rend(); ++it) {
        if (*it <= rem && chunk_feasible(cur_pos, *it, *it)) {
          chosen = *it;
          break;
        }
      }
      if (chosen == 0) break;
      plan.push_back(PfChunk{chosen, chosen});
      cur_pos += chosen;
      rem -= chosen;
    }
  };
  if (!can_pad) {
    greedy();
    return plan;
  }

  // Minimize the cost of the remaining aligned prefix (< max_L).
  const int n_states = aligned / min_L;
  constexpr double kInf = 1e18;
  constexpr double kPadMarginMs = 60.0;
  std::vector<double> dp(size_t(n_states + 1), kInf);
  std::vector<PfChunk> choice(size_t(n_states + 1), PfChunk{0, 0});
  dp[0] = 0.0;

  for (int s = 1; s <= n_states; ++s) {
    const int r = s * min_L;
    const int pos_for_r = cur_pos + (aligned - r);
    for (auto it = pf_lens.rbegin(); it != pf_lens.rend(); ++it) {
      const int L = *it;
      if (L > r || (L % min_L) != 0) continue;
      const int prev_s = s - (L / min_L);
      if (dp[size_t(prev_s)] >= kInf * 0.5) continue;
      if (!chunk_feasible(pos_for_r, L, L)) continue;
      const double cost = pf_chunk_cost_ms(L, L) + dp[size_t(prev_s)];
      if (cost < dp[size_t(s)]) {
        dp[size_t(s)] = cost;
        choice[size_t(s)] = PfChunk{L, L};
      }
    }
    if (r >= 4) {
      int pad_L = 0;
      for (int L : pf_lens) {
        if (L > r) {
          pad_L = L;
          break;
        }
      }
      if (pad_L > r && chunk_feasible(pos_for_r, r, pad_L)) {
        const double cost = pf_chunk_cost_ms(r, pad_L);
        if (cost + kPadMarginMs < dp[size_t(s)]) {
          dp[size_t(s)] = cost;
          choice[size_t(s)] = PfChunk{r, pad_L};
        }
      }
    }
  }

  if (dp[size_t(n_states)] >= kInf * 0.5) {
    // Fallback greedy
    rem = aligned;
    greedy();
    return plan;
  }

  int s = n_states;
  while (s > 0) {
    const PfChunk ch = choice[size_t(s)];
    if (ch.valid_L <= 0) break;
    plan.push_back(ch);
    s -= ch.valid_L / min_L;
  }
  return plan;
}

}  // namespace cv84x6::shifted
