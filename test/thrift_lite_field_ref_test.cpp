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

#include <bitset>
#include <compare>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <dwarfs/thrift_lite/field_ref.h>

namespace {

using testing::HasSubstr;
using testing::Throws;
using testing::ThrowsMessage;

namespace tl = dwarfs::thrift_lite;

struct widget {
  int x{0};
  void inc() { ++x; }
};

template <typename L, typename R>
void expect_comparisons(L const& lhs, R const& rhs,
                        std::partial_ordering expected) {
  EXPECT_EQ(lhs == rhs, expected == 0);
  EXPECT_EQ(rhs == lhs, expected == 0);
  EXPECT_EQ(lhs != rhs, expected != 0);
  EXPECT_EQ(rhs != lhs, expected != 0);
  EXPECT_EQ(lhs < rhs, expected < 0);
  EXPECT_EQ(rhs < lhs, expected > 0);
  EXPECT_EQ(lhs <= rhs, expected <= 0);
  EXPECT_EQ(rhs <= lhs, expected >= 0);
  EXPECT_EQ(lhs > rhs, expected > 0);
  EXPECT_EQ(rhs > lhs, expected < 0);
  EXPECT_EQ(lhs >= rhs, expected >= 0);
  EXPECT_EQ(rhs >= lhs, expected <= 0);
  EXPECT_EQ(lhs <=> rhs, expected);
  EXPECT_EQ(rhs <=> lhs, 0 <=> expected);
}

struct weakly_ordered {
  int x;

  bool operator==(weakly_ordered const&) const = default;
  std::weak_ordering operator<=>(weakly_ordered const& other) const {
    return x <=> other.x;
  }
};

struct equality_only {
  int x;
  bool operator==(equality_only const&) const = default;
};

template <typename L, typename R>
concept has_equality = requires(L const& lhs, R const& rhs) { lhs == rhs; };

template <typename L, typename R>
concept has_three_way = requires(L const& lhs, R const& rhs) { lhs <=> rhs; };

using widget_ref = tl::field_ref<widget&>;
using widget_opt_ref = tl::optional_field_ref<widget&, bool>;

static_assert(!has_equality<widget_ref, widget_ref>);
static_assert(!has_equality<widget_opt_ref, widget_opt_ref>);
static_assert(!has_equality<widget_ref, widget>);
static_assert(!has_equality<widget_opt_ref, widget>);
static_assert(!has_equality<widget_opt_ref, std::optional<widget>>);
static_assert(!has_three_way<widget_ref, widget_ref>);
static_assert(!has_three_way<widget_opt_ref, widget_opt_ref>);
static_assert(!has_three_way<widget_opt_ref, std::optional<widget>>);
static_assert(has_equality<widget_opt_ref, std::nullopt_t>);
static_assert(has_three_way<widget_opt_ref, std::nullopt_t>);

using equality_ref = tl::field_ref<equality_only&>;
using equality_opt_ref = tl::optional_field_ref<equality_only&, bool>;

static_assert(has_equality<equality_ref, equality_ref>);
static_assert(has_equality<equality_opt_ref, equality_opt_ref>);
static_assert(!has_three_way<equality_ref, equality_ref>);
static_assert(!has_three_way<equality_opt_ref, equality_opt_ref>);

template <typename R>
concept can_assign_int = requires(R r) { r = 1; };

template <typename R>
concept can_reset = requires(R r) { r.reset(); };

template <typename R>
concept can_emplace_int = requires(R r) { r.emplace(1); };

template <typename R>
concept has_to_optional = requires(R const& r) { r.to_optional(); };

template <typename R>
concept has_value_or_unique_ptr =
    requires(R const& r) { r.value_or(std::unique_ptr<int>{}); };

static_assert(std::is_same_v<tl::field_ref<int&>::value_type, int>);
static_assert(std::is_same_v<tl::field_ref<int const&>::value_type, int>);
static_assert(
    std::is_same_v<
        tl::optional_field_ref<int&, std::bitset<1>::reference>::value_type,
        int>);
static_assert(
    std::is_same_v<tl::optional_field_ref<int const&, bool>::value_type, int>);

static_assert(std::is_constructible_v<tl::field_ref<int&>, int&>);
static_assert(std::is_constructible_v<tl::field_ref<int const&>, int const&>);

static_assert(!can_assign_int<tl::field_ref<int const&>>);
static_assert(!can_reset<tl::optional_field_ref<int const&, bool>>);
static_assert(!can_emplace_int<tl::optional_field_ref<int const&, bool>>);
static_assert(!can_assign_int<tl::optional_field_ref<int const&, bool>>);

using move_only_opt_ref =
    tl::optional_field_ref<std::unique_ptr<int>&, std::bitset<1>::reference>;
static_assert(!has_to_optional<move_only_opt_ref>);
static_assert(!has_value_or_unique_ptr<move_only_opt_ref>);

} // namespace

TEST(field_ref, wraps_mutable_reference_and_supports_assignment_and_deref) {
  auto w = widget{.x = 1};

  auto ref = tl::field_ref<widget&>{w};
  EXPECT_EQ(ref->x, 1);

  ref->inc();
  EXPECT_EQ(w.x, 2);

  (*ref).x = 10;
  EXPECT_EQ(w.x, 10);

  ref = widget{.x = 42};
  EXPECT_EQ(w.x, 42);
}

TEST(field_ref, wraps_const_reference_and_supports_read_only_access) {
  auto const w = widget{.x = 7};

  auto ref = tl::field_ref<widget const&>{w};
  EXPECT_EQ(ref->x, 7);
  EXPECT_EQ((*ref).x, 7);
}

TEST(field_ref, preserves_rvalue_reference_qualifier) {
  auto v = std::make_unique<int>(123);

  auto ref = tl::field_ref<std::unique_ptr<int>&&>{v};
  static_assert(std::is_same_v<decltype(ref.value()), std::unique_ptr<int>&&>);

  ASSERT_TRUE(v);
  EXPECT_EQ(*v, 123);

  auto moved = ref.value();
  EXPECT_FALSE(v);
  ASSERT_TRUE(moved);
  EXPECT_EQ(*moved, 123);
}

TEST(field_ref, assignment_from_const_lvalue) {
  auto w = widget{.x = 1};
  auto const new_value = widget{.x = 42};

  auto ref = tl::field_ref<widget&>{w};
  ref = new_value;

  EXPECT_EQ(w.x, 42);
}

TEST(optional_field_ref, preserves_rvalue_reference_qualifier) {
  auto v = std::make_unique<int>(123);
  auto isset = std::bitset<1>{};
  isset[0] = true;

  auto ref =
      tl::optional_field_ref<std::unique_ptr<int>&&, std::bitset<1>::reference>{
          v, isset[0]};
  static_assert(std::is_same_v<decltype(ref.value()), std::unique_ptr<int>&&>);

  ASSERT_TRUE(v);
  EXPECT_EQ(*v, 123);

  auto moved = ref.value();
  EXPECT_FALSE(v);
  ASSERT_TRUE(moved);
  EXPECT_EQ(*moved, 123);
}

TEST(optional_field_ref, unset_state_behaves_like_empty_optional) {
  auto v = 0;
  auto isset = std::bitset<1>{};
  isset.reset();

  auto ref =
      tl::optional_field_ref<int&, std::bitset<1>::reference>{v, isset[0]};

  EXPECT_FALSE(ref.has_value());
  EXPECT_FALSE(static_cast<bool>(ref));
  EXPECT_EQ(ref.value_or(99), 99);
  EXPECT_FALSE(ref.to_optional().has_value());

  EXPECT_THAT([&] { ref.value(); }, Throws<std::bad_optional_access>());
  EXPECT_THAT([&] { *ref; }, Throws<std::bad_optional_access>());
  EXPECT_THAT([&] { ref.operator->(); }, Throws<std::bad_optional_access>());
}

TEST(optional_field_ref, assignment_sets_bit_and_updates_value) {
  auto v = 0;
  auto isset = std::bitset<1>{};
  isset.reset();

  auto ref =
      tl::optional_field_ref<int&, std::bitset<1>::reference>{v, isset[0]};

  ref = 7;

  EXPECT_TRUE(ref.has_value());
  EXPECT_TRUE(isset.test(0));
  EXPECT_EQ(v, 7);
  EXPECT_EQ(ref.value(), 7);
  EXPECT_EQ(*ref, 7);

  auto opt = ref.to_optional();
  ASSERT_TRUE(opt.has_value());
  EXPECT_EQ(*opt, 7);

  EXPECT_EQ(ref.value_or(123), 7);
}

TEST(optional_field_ref,
     emplace_sets_bit_assigns_constructed_value_and_returns_reference) {
  auto v = 1;
  auto isset = std::bitset<1>{};
  isset.reset();

  auto ref =
      tl::optional_field_ref<int&, std::bitset<1>::reference>{v, isset[0]};

  auto& r = ref.emplace(99);

  EXPECT_TRUE(ref.has_value());
  EXPECT_TRUE(isset.test(0));
  EXPECT_EQ(&r, &v);
  EXPECT_EQ(v, 99);
  EXPECT_EQ(ref.value(), 99);
}

TEST(optional_field_ref, reset_clears_bit_and_resets_underlying_value) {
  auto v = 123;
  auto isset = std::bitset<1>{};
  isset.set(0);

  auto ref =
      tl::optional_field_ref<int&, std::bitset<1>::reference>{v, isset[0]};

  ASSERT_TRUE(ref.has_value());
  ref.reset();

  EXPECT_FALSE(ref.has_value());
  EXPECT_FALSE(isset.test(0));
  EXPECT_EQ(v, 0);

  EXPECT_THAT([&] { ref.value(); }, Throws<std::bad_optional_access>());
}

TEST(optional_field_ref, operator_arrow_works_for_class_types_when_set) {
  auto v = widget{.x = 5};
  auto isset = std::bitset<1>{};
  isset.reset();

  auto ref =
      tl::optional_field_ref<widget&, std::bitset<1>::reference>{v, isset[0]};

  ref.emplace(widget{.x = 10});
  ref->inc();
  EXPECT_EQ(v.x, 11);
}

TEST(optional_field_ref, const_view_uses_bool_bitref_and_is_read_only) {
  auto v = 321;
  auto isset = std::bitset<1>{};
  isset.set(0);

  auto ref = tl::optional_field_ref<int const&, bool>{v, isset.test(0)};

  EXPECT_TRUE(ref.has_value());
  EXPECT_EQ(ref.value(), 321);

  auto opt = ref.to_optional();
  ASSERT_TRUE(opt.has_value());
  EXPECT_EQ(*opt, 321);

  EXPECT_EQ(ref.value_or(7), 321);
}

TEST(optional_field_ref, const_view_unset_throws_bad_optional_access) {
  auto v = 1;
  auto isset = std::bitset<1>{};
  isset.reset();

  auto ref = tl::optional_field_ref<int const&, bool>{v, isset.test(0)};

  EXPECT_FALSE(ref.has_value());

  EXPECT_THAT([&] { ref.value(); }, Throws<std::bad_optional_access>());
}

TEST(optional_field_ref, works_with_string_assignment_and_value_or_copy) {
  auto s = std::string{};
  auto isset = std::bitset<1>{};
  isset.reset();

  auto ref = tl::optional_field_ref<std::string&, std::bitset<1>::reference>{
      s, isset[0]};

  ref = "hello";
  EXPECT_TRUE(ref.has_value());
  EXPECT_EQ(s, "hello");
  EXPECT_EQ(ref.value(), "hello");

  EXPECT_EQ(ref.value_or("x"), "hello");

  ref.reset();
  EXPECT_FALSE(ref.has_value());
  EXPECT_EQ(ref.value_or("fallback"), "fallback");
}

TEST(optional_field_ref, assignment_from_const_lvalue) {
  auto s = std::string{"initial"};
  auto const new_value = std::string{"updated"};
  auto isset = std::bitset<1>{};
  isset.reset();

  auto ref = tl::optional_field_ref<std::string&, std::bitset<1>::reference>{
      s, isset[0]};

  ref = new_value;

  EXPECT_TRUE(ref.has_value());
  EXPECT_EQ(s, "updated");
}

TEST(optional_field_ref, assignment_from_compatible_non_array_rvalue) {
  auto s = std::string{"initial"};
  auto isset = std::bitset<1>{};
  isset.reset();

  auto ref = tl::optional_field_ref<std::string&, std::bitset<1>::reference>{
      s, isset[0]};

  ref = std::string_view{"moved"};

  EXPECT_TRUE(ref.has_value());
  EXPECT_EQ(s, "moved");
}

TEST(field_ref, copy_from_copies_value) {
  auto a = int{1};
  auto b = int{2};

  auto ra = tl::field_ref<int&>{a};
  auto rb = tl::field_ref<int&>{b};

  ra.copy_from(rb);
  EXPECT_EQ(a, 2);
}

TEST(field_ref, copy_from_allows_convertible_assignment) {
  auto a = long{0};
  auto b = int{5};

  auto ra = tl::field_ref<long&>{a};
  auto rb = tl::field_ref<int&>{b};

  ra.copy_from(rb);
  EXPECT_EQ(a, 5);
}

TEST(field_ref, reset_assigns_default_value) {
  auto x = int{7};
  auto rx = tl::field_ref<int&>{x};

  rx.reset();
  EXPECT_EQ(x, 0);

  auto s = std::string{"hello"};
  auto rs = tl::field_ref<std::string&>{s};

  rs.reset();
  EXPECT_TRUE(s.empty());
}

TEST(field_ref, ensure_returns_reference_to_underlying_value) {
  auto x = int{3};
  auto r = tl::field_ref<int&>{x};

  auto& ref = r.ensure();
  ref = 9;

  EXPECT_EQ(x, 9);
  EXPECT_EQ(r.value(), 9);
}

TEST(field_ref, subscript_forwards_to_underlying_container) {
  auto v = std::vector<int>{1, 2, 3};
  auto r = tl::field_ref<std::vector<int>&>{v};

  EXPECT_EQ(r[1], 2);

  r[1] = 42;
  EXPECT_EQ(v[1], 42);

  auto m = std::map<int, int>{};
  auto rm = tl::field_ref<std::map<int, int>&>{m};

  rm[7] = 11;
  EXPECT_EQ(m[7], 11);
}

TEST(optional_field_ref, copy_from_propagates_set_state_and_value) {
  auto a = int{123};
  auto b = int{0};

  auto bits_a = std::bitset<1>{};
  auto bits_b = std::bitset<1>{};

  bits_a.set(0);
  bits_b.reset(0);

  auto ra =
      tl::optional_field_ref<int&, std::bitset<1>::reference>{a, bits_a[0]};
  auto rb =
      tl::optional_field_ref<int&, std::bitset<1>::reference>{b, bits_b[0]};

  rb.copy_from(ra);
  EXPECT_TRUE(rb.has_value());
  EXPECT_EQ(b, 123);

  ra.reset();
  EXPECT_FALSE(ra.has_value());

  b = 777;
  rb.copy_from(ra);
  EXPECT_FALSE(rb.has_value());
  EXPECT_EQ(
      b, 777); // value is irrelevant when unset; copy_from doesn't overwrite it
}

TEST(optional_field_ref, copy_from_allows_convertible_assignment) {
  auto a = int{5};
  auto b = long{0};

  auto bits_a = std::bitset<1>{};
  auto bits_b = std::bitset<1>{};

  bits_a.set(0);
  bits_b.reset(0);

  auto ra =
      tl::optional_field_ref<int&, std::bitset<1>::reference>{a, bits_a[0]};
  auto rb =
      tl::optional_field_ref<long&, std::bitset<1>::reference>{b, bits_b[0]};

  rb.copy_from(ra);
  EXPECT_TRUE(rb.has_value());
  EXPECT_EQ(b, 5);
}

TEST(optional_field_ref, ensure_emplaces_when_unset_and_returns_reference) {
  auto x = int{99};
  auto bits = std::bitset<1>{};
  bits.reset(0);

  auto r = tl::optional_field_ref<int&, std::bitset<1>::reference>{x, bits[0]};

  EXPECT_FALSE(r.has_value());

  auto& ref = r.ensure();
  EXPECT_TRUE(r.has_value());
  EXPECT_EQ(ref, 0); // default-constructed by emplace()

  ref = 7;
  EXPECT_EQ(x, 7);
  EXPECT_EQ(r.value(), 7);
}

TEST(optional_field_ref, ensure_does_not_reinitialize_when_set) {
  auto s = std::string{};
  auto bits = std::bitset<1>{};

  auto r = tl::optional_field_ref<std::string&, std::bitset<1>::reference>{
      s, bits[0]};

  r.emplace("x");
  EXPECT_TRUE(r.has_value());
  EXPECT_EQ(r.value(), "x");

  auto& ref = r.ensure();
  EXPECT_EQ(ref, "x");
  EXPECT_EQ(s, "x");
}

TEST(field_ref, comparisons) {
  auto a = 7;
  auto b = 7;
  auto const c = 3L;
  auto ra = tl::field_ref<int&>{a};
  auto rb = tl::field_ref<int&>{b};
  auto rc = tl::field_ref<long const&>{c};

  EXPECT_EQ(ra, rb);

  expect_comparisons(ra, rb, std::strong_ordering::equal);
  expect_comparisons(ra, tl::field_ref<int const&>{b},
                     std::strong_ordering::equal);
  expect_comparisons(ra, rc, std::strong_ordering::greater);
  expect_comparisons(ra, 7L, std::strong_ordering::equal);
  expect_comparisons(ra, 3, std::strong_ordering::greater);
  expect_comparisons(ra, 9, std::strong_ordering::less);

  static_assert(std::same_as<decltype(ra <=> rc), std::strong_ordering>);
}

TEST(optional_field_ref, comparisons) {
  auto a = 7;
  auto b = 7;
  auto const c = 3L;
  auto bits_a = std::bitset<2>{};
  auto bits_b = std::bitset<3>{};
  auto ra =
      tl::optional_field_ref<int&, std::bitset<2>::reference>{a, bits_a[0]};
  auto rb =
      tl::optional_field_ref<int&, std::bitset<3>::reference>{b, bits_b[0]};
  auto rc = tl::optional_field_ref<long const&, bool>{c, true};
  auto rd = tl::optional_field_ref<long const&, bool>{c, false};
  auto re =
      tl::optional_field_ref<int&, std::bitset<2>::reference>{b, bits_a[1]};

  EXPECT_EQ(ra, re);

  expect_comparisons(ra, rd, std::strong_ordering::equal);
  expect_comparisons(ra, rb, std::strong_ordering::equal);
  expect_comparisons(ra, re, std::strong_ordering::equal);
  expect_comparisons(ra, rc, std::strong_ordering::less);
  expect_comparisons(ra, 7, std::strong_ordering::less);

  bits_a.set();
  bits_b.set();

  EXPECT_EQ(ra, re);
  EXPECT_EQ(ra, rb);

  expect_comparisons(ra, tl::optional_field_ref<int const&, bool>{b, true},
                     std::strong_ordering::equal);
  expect_comparisons(ra, re, std::strong_ordering::equal);
  expect_comparisons(ra, rb, std::strong_ordering::equal);
  expect_comparisons(ra, rc, std::strong_ordering::greater);
  expect_comparisons(ra, rd, std::strong_ordering::greater);
  expect_comparisons(ra, 7L, std::strong_ordering::equal);
  expect_comparisons(ra, 3, std::strong_ordering::greater);
  expect_comparisons(ra, 9, std::strong_ordering::less);

  static_assert(std::same_as<decltype(ra <=> rc), std::strong_ordering>);
}

TEST(optional_field_ref, comparisons_with_optional_and_nullopt) {
  auto a = 7;
  auto bits = std::bitset<1>{};
  auto ref =
      tl::optional_field_ref<int&, std::bitset<1>::reference>{a, bits[0]};
  auto required = tl::field_ref<int&>{a};
  auto const empty = std::optional<long>{};
  auto const smaller = std::optional<long>{3};
  auto const equal = std::optional<long>{7};
  auto const larger = std::optional<long>{9};

  expect_comparisons(ref, std::nullopt, std::strong_ordering::equal);
  expect_comparisons(ref, empty, std::strong_ordering::equal);
  expect_comparisons(ref, equal, std::strong_ordering::less);
  expect_comparisons(ref, required, std::strong_ordering::less);

  bits.set();

  expect_comparisons(ref, std::nullopt, std::strong_ordering::greater);
  expect_comparisons(ref, empty, std::strong_ordering::greater);
  expect_comparisons(ref, smaller, std::strong_ordering::greater);
  expect_comparisons(ref, equal, std::strong_ordering::equal);
  expect_comparisons(ref, larger, std::strong_ordering::less);
  expect_comparisons(ref, required, std::strong_ordering::equal);

  expect_comparisons(required, std::nullopt, std::strong_ordering::greater);
  expect_comparisons(required, empty, std::strong_ordering::greater);
  expect_comparisons(required, smaller, std::strong_ordering::greater);
  expect_comparisons(required, equal, std::strong_ordering::equal);
  expect_comparisons(required, larger, std::strong_ordering::less);
}

TEST(optional_field_ref, false_is_an_engaged_value) {
  auto const value = false;
  auto empty = tl::optional_field_ref<bool const&, bool>{value, false};
  auto ref = tl::optional_field_ref<bool const&, bool>{value, true};
  expect_comparisons(empty, ref, std::strong_ordering::less);
  expect_comparisons(ref, false, std::strong_ordering::equal);
  expect_comparisons(ref, std::optional<bool>{false},
                     std::strong_ordering::equal);
  expect_comparisons(ref, std::nullopt, std::strong_ordering::greater);
}

TEST(field_ref, string_comparisons) {
  auto s = std::string{"hello"};
  auto ref = tl::field_ref<std::string&>{s};
  auto opt = tl::optional_field_ref<std::string&, bool>{s, true};
  auto const other = std::optional<std::string>{"hello"};

  expect_comparisons(ref, "hello", std::strong_ordering::equal);
  expect_comparisons(ref, std::string_view{"hell"},
                     std::strong_ordering::greater);
  expect_comparisons(opt, "hello", std::strong_ordering::equal);
  expect_comparisons(opt, std::string_view{"hell"},
                     std::strong_ordering::greater);
  expect_comparisons(opt, other, std::strong_ordering::equal);
  expect_comparisons(opt, ref, std::strong_ordering::equal);
}

TEST(field_ref, floating_point_comparisons_preserve_partial_ordering) {
  auto const nan = std::numeric_limits<double>::quiet_NaN();
  auto const value = 2.0;
  auto ref = tl::field_ref<double const&>{nan};
  auto other = tl::field_ref<double const&>{value};
  auto opt = tl::optional_field_ref<double const&, bool>{nan, true};
  auto empty = tl::optional_field_ref<double const&, bool>{value, false};

  static_assert(std::same_as<decltype(ref <=> other), std::partial_ordering>);
  static_assert(std::same_as<decltype(opt <=> value), std::partial_ordering>);
  static_assert(std::same_as<decltype(opt <=> empty), std::partial_ordering>);
  static_assert(std::same_as<decltype(opt <=> std::optional<double>{}),
                             std::partial_ordering>);

  expect_comparisons(ref, other, std::partial_ordering::unordered);
  expect_comparisons(ref, value, std::partial_ordering::unordered);
  expect_comparisons(opt, value, std::partial_ordering::unordered);
  expect_comparisons(opt, other, std::partial_ordering::unordered);
  expect_comparisons(opt, std::optional<double>{value},
                     std::partial_ordering::unordered);
  expect_comparisons(opt, empty, std::partial_ordering::greater);
  expect_comparisons(empty, value, std::partial_ordering::less);
  expect_comparisons(empty, std::optional<double>{},
                     std::partial_ordering::equivalent);
}

TEST(field_ref, weak_ordering_is_preserved) {
  auto a = weakly_ordered{1};
  auto b = weakly_ordered{2};
  auto ra = tl::field_ref<weakly_ordered&>{a};
  auto rb = tl::field_ref<weakly_ordered&>{b};
  auto opt = tl::optional_field_ref<weakly_ordered&, bool>{a, true};
  auto empty = tl::optional_field_ref<weakly_ordered&, bool>{b, false};

  static_assert(std::same_as<decltype(ra <=> rb), std::weak_ordering>);
  static_assert(std::same_as<decltype(opt <=> empty), std::weak_ordering>);
  static_assert(std::same_as<decltype(empty <=> a), std::weak_ordering>);
  static_assert(std::same_as<decltype(opt <=> std::optional<weakly_ordered>{}),
                             std::weak_ordering>);

  expect_comparisons(ra, rb, std::weak_ordering::less);
  expect_comparisons(opt, b, std::weak_ordering::less);
  expect_comparisons(opt, empty, std::weak_ordering::greater);
  expect_comparisons(empty, a, std::weak_ordering::less);
  expect_comparisons(opt, std::optional<weakly_ordered>{b},
                     std::weak_ordering::less);
}

TEST(field_ref, comparisons_do_not_copy_or_move_referenced_values) {
  auto value = std::make_unique<int>(123);
  auto ref = tl::field_ref<std::unique_ptr<int>&&>{value};
  auto opt = tl::optional_field_ref<std::unique_ptr<int>&&, bool>{value, true};
  auto const other = std::optional<std::unique_ptr<int>>{};

  expect_comparisons(ref, value, std::strong_ordering::equal);
  expect_comparisons(opt, value, std::strong_ordering::equal);
  expect_comparisons(opt, ref, std::strong_ordering::equal);
  expect_comparisons(opt, other, std::strong_ordering::greater);

  ASSERT_TRUE(value);
  EXPECT_EQ(*value, 123);
}

TEST(field_ref, equality_does_not_require_three_way_comparison) {
  auto a = equality_only{1};
  auto b = equality_only{1};
  auto ref = tl::field_ref<equality_only&>{a};
  auto other = tl::field_ref<equality_only&>{b};
  auto opt = tl::optional_field_ref<equality_only&, bool>{a, true};
  auto empty = tl::optional_field_ref<equality_only&, bool>{b, false};

  EXPECT_EQ(ref, other);
  EXPECT_EQ(ref, opt);
  EXPECT_EQ(opt, b);
  EXPECT_EQ(b, opt);
  EXPECT_EQ(empty, std::optional<equality_only>{});
  EXPECT_EQ(std::optional<equality_only>{}, empty);
  EXPECT_NE(opt, empty);
  EXPECT_NE(empty, opt);
  EXPECT_NE(ref, empty);
  EXPECT_NE(empty, ref);
}
