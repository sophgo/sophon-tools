#pragma once

#include "cv84x6_expert_plan.h"
#include <cstdint>
#include <vector>

namespace cv84x6::q4expert {

// One X and one Y leave 24 IO tags for W4 and BF16 scale pairs.
inline constexpr int kMaxWidth = experts::kMaxExpertGroup;
using Stages = experts::ExpertStages;

// Each layer's three projections share a 512 KiB weight stride and
// a 16 KiB scale stride. Check all gaps before exposing either view.
inline bool valid_offsets(uint64_t gw, uint64_t gs, uint64_t uw, uint64_t us,
                          uint64_t dw, uint64_t ds) {
  constexpr uint64_t MiB = 1u << 20;
  return ds <= UINT64_MAX - 399 * MiB && gs == ds + 4 * MiB &&
         uw == ds + 8 * MiB && dw == ds + 137 * MiB &&
         gw == ds + 266 * MiB && us == ds + 395 * MiB;
}

using Cut = experts::ExpertCut;

// QSA may limit both the bank and the launch cost at model load.
template <class Slice>
inline std::vector<Cut> plan(const std::vector<Slice>& order, const Stages& sizes,
                             int bank_rows, int launch_rows = experts::kExpertLaunchRows,
                             const experts::StageIndex& index = {}) {
  return experts::ordered_cuts<false>(order, sizes, index, bank_rows, launch_rows);
}

}  // namespace cv84x6::q4expert
