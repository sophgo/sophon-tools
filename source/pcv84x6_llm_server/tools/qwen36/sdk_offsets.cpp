// Host-only reproducer for tpu-runtime 3cbaef2 and c14468a. No model or device.
// g++ -std=c++17 -I$SDK/include sdk_offsets.cpp $RT/src/backend/CV84X6.cpp -o offsets
#include "backend/launcher.hpp"
#include "bmruntime.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <utility>

BMRT_LogLevel BMRT_LOG_LEVEL_THRESHOLD = WARNING;
extern "C" size_t bmrt_data_type_size(bm_data_type_t) { return 2; }
extern "C" bm_status_t bm_thread_sync_from_core(bm_handle_t, int) { return BM_ERR_NOFEATURE; }
extern "C" bm_status_t bm_get_tpu_scalar_num(bm_handle_t, unsigned int*) { return BM_ERR_NOFEATURE; }

template<typename T, typename = void>
struct HasFixedNeuron : std::false_type {};
template<typename T>
struct HasFixedNeuron<T, std::void_t<decltype(std::declval<T>().core_fixed_neuron)>>
    : std::true_type {};

template<typename Net>
int check_offsets() {
  using namespace bmruntime;
  addr_t layout{};
  layout.tag = {40, 5, 31};
  Launcher_CV84X6 launcher(layout);
  int count = 0, errors = 0;
  for (bool fixed : {false, true}) {
    if (!HasFixedNeuron<Net>::value && fixed) break;
    for (int ni = 1; ni < 26; ++ni) {
      Net net{};
      if constexpr (HasFixedNeuron<Net>::value) net.core_fixed_neuron = fixed;
      net.neuron_start_addr = {0x100000};
      net.neuron_size = {65536};
      net.core_list = {0,1,2,3};
      net.core_commands.resize(4);
      for (int i = 0; i < 26; ++i) {
        tpu_tensor_info_t t{};
        t.dtype = BM_BFLOAT16;
        t.user_global_addr = 0x1234000000ull + i*4096;
        t.compiled_global_addr = uint64_t(4+i) << 40;
        t.n = t.c = t.h = 1;
        t.w = 2048;
        (i < ni ? net.input_info : net.output_info).push_back(t);
      }
      api_info_t info;
      launcher.fill_api_info(net, info);
      if (info.api_data.size() != 4) return 2;
      for (const auto& block : info.api_data) {
        for (int i = 0; i < 26; ++i) {
          size_t pos = i < ni ? info.input_addr_offset.at(i) : info.output_addr_offset.at(i-ni);
          ++count;
          if (pos != size_t(4+20*i+(i < ni ? 0 : 4)) || pos+8 > block.size()) {
            ++errors;
            continue;
          }
          uint64_t addr;
          std::memcpy(&addr, block.data()+pos, sizeof(addr));
          errors += addr != 0x1234000000ull + i*4096;
        }
      }
    }
  }
  std::printf("address offsets checked=%d errors=%d\n", count, errors);
  return errors ? 1 : 0;
}

int main() { return check_offsets<bmruntime::tpu_net_info_t>(); }
