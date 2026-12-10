#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Exact C++23 port of PaddleX 3.8 layout_analysis/utils.py::compute_reading_order
// (D^2RO: directed acyclic reading-order graph decoded from rel_logits + roor_logits).

std::vector<int> ComputePaddleDocD2RoOrder(
    const std::vector<int64_t>& queryIndices,
    const float* relLogits,
    const float* roorLogits,
    size_t queryCount);
