#pragma once

namespace cv84x6 {

// Borrowed only for the duration of load(). The runtime copies the ids.
// No list means normal BMRT scheduling. A zero width means infer from graph.
struct CoreOptions {
  const int* ids = nullptr;
  int count = 0;
  int declared = 0;
};

}  // namespace cv84x6
