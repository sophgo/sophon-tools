#pragma once

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <vector>

namespace cv84x6::experts {

// FP32 expert accumulation order is observable. Form the same buckets as
// the original 16,32,...,1024 graph, then choose the smallest common M
// for each already-ordered group of experts. Keep custom layouts usable.
inline int expert_stage(const std::vector<int>& sizes, int rows, bool group = false) {
  int best = -1;
  for (size_t i = 0; i < sizes.size(); ++i) {
    const int m = sizes[i];
    if (m < rows || (group && (m < 16 || (m & (m - 1))))) continue;
    if (best < 0 || m < sizes[static_cast<size_t>(best)]) best = static_cast<int>(i);
  }
  return best;
}

inline constexpr int kMaxExpertGroup = 12;  // X + 12 weight/scale pairs + Y = 26 IO tags.
using ExpertStages = std::array<std::vector<int>, kMaxExpertGroup + 1>;

inline constexpr int kExpertLaunchRows = 320;

struct ExpertCut {
  int width = 0;
  int stage = -1;
  int cost = INT_MAX;
};

// Compile the validated M buckets once at load. Querying the next larger
// bucket is on the hot path of both the first and the repacked wave.
// Bound scratch independently of custom graph sizes. A missing index or a
// larger custom M uses the same lower_bound as the reference planner.
class StageIndex {
 public:
  void build(const ExpertStages& stages) {
    int limit = 0;
    for (const auto& sizes : stages)
      if (!sizes.empty()) limit = std::max(limit, sizes.back());
    table_.resize(std::min(limit, 1024) + 1);
    for (int w = 1; w <= kMaxExpertGroup; ++w) {
      const auto& sizes = stages[w];
      size_t stage = 0;
      for (size_t row = 0; row < table_.size(); ++row) {
        while (stage < sizes.size() && sizes[stage] < int(row)) ++stage;
        table_[row][w] = stage < sizes.size() ? int(stage) : -1;
      }
    }
  }

  int find(const ExpertStages& stages, int width, int rows) const {
    if (size_t(rows) < table_.size()) return table_[rows][width];
    const auto& sizes = stages[width];
    const auto it = std::lower_bound(sizes.begin(), sizes.end(), rows);
    return it == sizes.end() ? -1 : int(it - sizes.begin());
  }

 private:
  std::vector<std::array<int, kMaxExpertGroup + 1>> table_;
};

// Only move cuts between adjacent slices. The measured launch cost trades
// submissions against padding. On ties prefer the wider group, as before.
// QSA can skip an unrepresentable suffix when a wider group spans it.
template <bool RequireEverySuffix, typename Slice>
inline std::vector<ExpertCut> ordered_cuts(const std::vector<Slice>& order,
                                           const ExpertStages& stages, const StageIndex& index,
                                           int bank_rows, int launch_rows) {
  const int n = static_cast<int>(order.size());
  std::vector<ExpertCut> best(n + 1);
  best[n].cost = 0;
  for (int i = n - 1; i >= 0; --i) {
    if (order[i].valid_rows <= 0) return {};
    int needed = 0;
    for (int w = 1; w <= std::min(n - i, kMaxExpertGroup); ++w) {
      needed = std::max(needed, order[i + w - 1].valid_rows);
      const int stage = index.find(stages, w, needed);
      if (stage < 0 || best[i + w].cost == INT_MAX) continue;
      const auto rows = static_cast<long long>(stages[w][stage]) * w;
      if (rows > bank_rows) continue;
      const auto cost = best[i + w].cost + launch_rows + rows;
      if (cost <= best[i].cost) best[i] = {w, stage, int(cost)};
    }
    if (RequireEverySuffix && !best[i].width) return {};
  }
  if (!RequireEverySuffix && !best[0].width) return {};
  return best;
}

template <typename Slice>
inline std::vector<ExpertCut> expert_cuts(const std::vector<Slice>& order,
                                          const ExpertStages& stages, const StageIndex& index = {}) {
  return ordered_cuts<true>(order, stages, index, INT_MAX, kExpertLaunchRows);
}

struct ExpSlice {
  int exp = 0;
  int hit_off = 0;
  int valid_rows = 0;
  int slot_off = 0;
  int ordinal = 0;
};

struct ExpJob {
  int count = 1;
  int st_idx = 0;
  int M = 0;
  ExpSlice sl[kMaxExpertGroup]{};
};

inline std::vector<ExpJob> expert_jobs(const std::vector<ExpSlice>& slices,
                                       const ExpertStages& stages, const StageIndex& index = {}) {
  const auto cuts = expert_cuts(slices, stages, index);
  if (cuts.empty()) return {};
  std::vector<ExpJob> jobs;
  jobs.reserve((slices.size() + kMaxExpertGroup - 1) / kMaxExpertGroup);
  for (size_t i = 0; i < slices.size(); i += cuts[i].width) {
    auto& job = jobs.emplace_back();
    job.count = cuts[i].width;
    job.st_idx = cuts[i].stage;
    job.M = stages[job.count][job.st_idx];
    std::copy_n(slices.begin() + i, job.count, job.sl);
  }
  return jobs;
}

struct ExpertWave {
  // jobs controls TPU dispatch. slices controls the CPU sum, in the
  // original power-of-two bucket order even when the TPU slots move.
  std::vector<ExpJob> jobs;
  std::vector<ExpSlice> slices;
  int used_rows = 0;
  int valid_rows = 0;
  int tpu_gather_st = -1;
  int tpu_gather_R = 0;

  void append(ExpJob job) {
    for (int k = 0; k < job.count; ++k) {
      auto& part = job.sl[k];
      part.slot_off = used_rows;
      used_rows += job.M;
      valid_rows += part.valid_rows;
      slices.push_back(part);
    }
    jobs.push_back(job);
  }

  // Only permute independent expert evaluations within this wave.
  // Every hit retains its position in the FP32 reduction, including
  // when one expert was split across two chunks of a long prompt.
  void repack(const ExpertStages& stages, int capacity, const StageIndex& index = {}) {
    if (slices.size() < 2) return;
    auto sorted = slices;
    for (size_t i = 0; i < sorted.size(); ++i) sorted[i].ordinal = int(i);
    std::stable_sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
      return a.valid_rows > b.valid_rows;
    });
    ExpertWave packed;
    for (const auto& job : expert_jobs(sorted, stages, index)) packed.append(job);
    if (packed.used_rows > capacity || packed.slices.size() != slices.size()) return;
    const auto cost = [](const ExpertWave& w) {
      return w.used_rows + int(w.jobs.size()) * kExpertLaunchRows;
    };
    if (cost(packed) >= cost(*this)) return;
    for (const auto& part : packed.slices) slices[part.ordinal].slot_off = part.slot_off;
    used_rows = packed.used_rows;
    jobs.swap(packed.jobs);
  }
};

}  // namespace cv84x6::experts
