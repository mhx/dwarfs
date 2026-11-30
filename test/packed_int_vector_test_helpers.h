/* vim:set ts=2 sw=2 sts=2 et: */
/**
 * \author     Marcus Holland-Moritz (github@mhxnet.de)
 * \copyright  Copyright (c) Marcus Holland-Moritz
 *
 * This file is part of dwarfs.
 *
 * dwarfs is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * dwarfs is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with dwarfs.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>
#include <limits>
#include <numeric>
#include <random>
#include <ranges>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <dwarfs/container/compact_packed_int_vector.h>
#include <dwarfs/container/packed_int_vector.h>
#include <dwarfs/container/segmented_packed_int_vector.h>

namespace dwarfs::test {

template <container::packed_vector_value T>
struct packed_int_vector_type_selector {
  using type = container::packed_int_vector<T>;
  using auto_type = container::auto_packed_int_vector<T>;
};

template <container::packed_vector_value T>
struct compact_packed_int_vector_type_selector {
  using type = container::compact_packed_int_vector<T>;
  using auto_type = container::compact_auto_packed_int_vector<T>;
};

template <typename T>
std::string packed_scalar_name() {
  return std::string{std::is_signed_v<T> ? "i" : "u"} +
         std::to_string(sizeof(T) * CHAR_BIT);
}

struct packed_scalar_type_names {
  template <typename Selector>
  static std::string GetName(int) {
    using vec = typename Selector::type;
    return packed_scalar_name<typename vec::value_type>() +
           (vec::has_inline_storage ? "_compact" : "_heap");
  }
};

struct packed_storage_type_names {
  template <typename Selector>
  static std::string GetName(int) {
    using vec = typename Selector::template type<uint32_t>;
    return vec::has_inline_storage ? "compact" : "heap";
  }
};

} // namespace dwarfs::test
