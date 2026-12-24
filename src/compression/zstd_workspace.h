/* SPDX-License-Identifier: MIT */

#pragma once

#include <cstddef>

namespace dwarfs {

std::size_t estimate_zstd_workspace(int level, std::size_t data_size);

} // namespace dwarfs
