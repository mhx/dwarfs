/* vim:set ts=2 sw=2 sts=2 et: */
/**
 * \author     Marcus Holland-Moritz (github@mhxnet.de)
 * \copyright  Copyright (c) Marcus Holland-Moritz
 *
 * This file is part of dwarfs.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the “Software”), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED “AS IS”, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <compare>
#include <concepts>
#include <functional>
#include <optional>
#include <type_traits>
#include <utility>

#include <dwarfs/thrift_lite/detail/concepts.h>

namespace dwarfs::thrift_lite {

namespace detail {

template <typename Ref>
using pointee_t = std::remove_reference_t<Ref>;

template <typename Ref>
constexpr inline bool is_mutable_ref_v = !std::is_const_v<pointee_t<Ref>>;

template <typename BitRef>
concept bool_ref = requires(BitRef b) {
  { static_cast<bool>(b) } -> std::same_as<bool>;
};

template <typename BitRef>
concept mutable_bool_ref = bool_ref<BitRef> && requires(BitRef b) {
  { b = false } -> std::same_as<BitRef&>;
  { b = true } -> std::same_as<BitRef&>;
};

} // namespace detail

template <typename Ref>
  requires(std::is_reference_v<Ref>)
class field_ref {
 public:
  static constexpr bool is_mutable = detail::is_mutable_ref_v<Ref>;
  using value_type = std::remove_cv_t<detail::pointee_t<Ref>>;

  explicit field_ref(Ref ref) noexcept
    requires(!std::is_rvalue_reference_v<Ref>)
      : ptr_{&ref} {}

  explicit field_ref(value_type& ref) noexcept
    requires(std::is_rvalue_reference_v<Ref>)
      : ptr_{&ref} {}

  field_ref& operator=(value_type const& v)
      noexcept(std::is_nothrow_copy_assignable_v<value_type>)
    requires is_mutable
  {
    *ptr_ = v;
    return *this;
  }

  field_ref& operator=(value_type&& v)
      noexcept(std::is_nothrow_move_assignable_v<value_type>)
    requires is_mutable
  {
    *ptr_ = std::move(v);
    return *this;
  }

  template <typename U>
  void copy_from(field_ref<U> const& other)
      noexcept(std::is_nothrow_assignable_v<Ref, U>)
    requires(is_mutable && std::assignable_from<Ref, U>)
  {
    *ptr_ = other.value();
  }

  auto has_value() const noexcept -> bool { return true; }

  auto value() const noexcept -> Ref { return static_cast<Ref>(*ptr_); }

  auto operator*() const noexcept -> Ref { return value(); }

  auto
  operator->() const noexcept -> std::add_pointer_t<detail::pointee_t<Ref>> {
    return ptr_;
  }

  template <typename U>
    requires(is_mutable && !std::is_array_v<std::remove_reference_t<U>> &&
             std::assignable_from<detail::pointee_t<Ref>&, U>)
  auto operator=(U&& v) -> field_ref& {
    *ptr_ = std::forward<U>(v);
    return *this;
  }

  template <typename U>
    requires(is_mutable && std::is_array_v<std::remove_reference_t<U>> &&
             std::assignable_from<detail::pointee_t<Ref>&,
                                  decltype(std::data(std::declval<U>()))>)
  auto operator=(U&& v) -> field_ref& {
    *ptr_ = std::data(std::forward<U>(v));
    return *this;
  }

  auto operator+=(value_type const& v) -> field_ref&
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    *ptr_ += v;
    return *this;
  }

  auto operator-=(value_type const& v) -> field_ref&
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    *ptr_ -= v;
    return *this;
  }

  auto operator++() -> field_ref&
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    ++(*ptr_);
    return *this;
  }

  auto operator++(int) -> value_type
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    return (*ptr_)++;
  }

  auto operator--() -> field_ref&
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    --(*ptr_);
    return *this;
  }

  auto operator--(int) -> value_type
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    return (*ptr_)--;
  }

  void reset() noexcept
    requires is_mutable
  {
    *ptr_ = value_type{};
  }

  auto ensure() noexcept -> Ref
    requires is_mutable
  {
    return value();
  }

  template <typename I>
  auto operator[](I&& i) const -> decltype(auto) {
    return value()[std::forward<I>(i)];
  }

 private:
  std::add_pointer_t<detail::pointee_t<Ref>> ptr_;
};

template <typename Ref, typename BitRef>
  requires(std::is_reference_v<Ref> && detail::bool_ref<BitRef>)
class optional_field_ref {
 public:
  static constexpr bool is_mutable =
      detail::is_mutable_ref_v<Ref> && detail::mutable_bool_ref<BitRef>;
  using value_type = std::remove_cv_t<detail::pointee_t<Ref>>;

  optional_field_ref(Ref ref, BitRef const& is_set) noexcept
    requires(!std::is_rvalue_reference_v<Ref>)
      : ptr_{&ref}
      , is_set_{is_set} {}

  optional_field_ref(value_type& ref, BitRef const& is_set) noexcept
    requires(std::is_rvalue_reference_v<Ref>)
      : ptr_{&ref}
      , is_set_{is_set} {}

  optional_field_ref& operator=(value_type const& v)
      noexcept(std::is_nothrow_copy_assignable_v<value_type>)
    requires is_mutable
  {
    *ptr_ = v;
    is_set_ = true;
    return *this;
  }

  optional_field_ref& operator=(value_type&& v)
      noexcept(std::is_nothrow_move_assignable_v<value_type>)
    requires is_mutable
  {
    *ptr_ = std::move(v);
    is_set_ = true;
    return *this;
  }

  template <typename U, typename V>
  void copy_from(optional_field_ref<U, V> const& other)
      noexcept(std::is_nothrow_assignable_v<Ref, U>)
    requires is_mutable
  {
    bool const other_has_value = other.has_value();
    if (other_has_value) {
      *ptr_ = other.value();
    }
    is_set_ = other_has_value;
  }

  auto has_value() const noexcept -> bool { return static_cast<bool>(is_set_); }

  explicit operator bool() const noexcept { return has_value(); }

  auto value() const -> Ref {
    if (!has_value()) {
      throw std::bad_optional_access{};
    }
    return static_cast<Ref>(*ptr_);
  }

  auto operator*() const -> Ref { return value(); }

  auto operator->() const -> std::add_pointer_t<detail::pointee_t<Ref>> {
    return &value();
  }

  template <typename U = value_type>
    requires(std::copy_constructible<value_type> &&
             !std::is_array_v<std::remove_reference_t<U>> &&
             std::constructible_from<value_type, U>)
  auto value_or(U&& default_value) const -> value_type {
    if (has_value()) {
      return value_type(static_cast<Ref>(*ptr_));
    }
    return value_type(std::forward<U>(default_value));
  }

  template <typename U = value_type>
    requires(std::copy_constructible<value_type> &&
             std::is_array_v<std::remove_reference_t<U>> &&
             std::constructible_from<value_type,
                                     decltype(std::data(std::declval<U>()))>)
  auto value_or(U&& default_value) const -> value_type {
    if (has_value()) {
      return value_type(static_cast<Ref>(*ptr_));
    }
    return value_type(std::data(std::forward<U>(default_value)));
  }

  template <typename U = value_type>
    requires(std::copy_constructible<value_type>)
  auto to_optional() const -> std::optional<value_type> {
    if (!has_value()) {
      return std::nullopt;
    }
    return std::optional<value_type>(value_type(static_cast<Ref>(*ptr_)));
  }

  template <typename... Args>
    requires(is_mutable &&
             (sizeof...(Args) != 1 ||
              !std::is_array_v<std::remove_reference_t<
                  std::tuple_element_t<0, std::tuple<Args...>>>>) &&
             std::constructible_from<value_type, Args...> &&
             std::assignable_from<detail::pointee_t<Ref>&, value_type>)
  auto emplace(Args&&... args) -> detail::pointee_t<Ref>& {
    is_set_ = true;
    *ptr_ = value_type(std::forward<Args>(args)...);
    return *ptr_;
  }

  template <typename U>
    requires(is_mutable && std::is_array_v<std::remove_reference_t<U>> &&
             std::constructible_from<value_type,
                                     decltype(std::data(std::declval<U>()))>)
  auto emplace(U&& v) -> detail::pointee_t<Ref>& {
    is_set_ = true;
    *ptr_ = value_type(std::data(std::forward<U>(v)));
    return *ptr_;
  }

  template <typename U>
    requires(is_mutable && !std::is_array_v<std::remove_reference_t<U>> &&
             std::assignable_from<detail::pointee_t<Ref>&, U>)
  auto operator=(U&& v) -> optional_field_ref& {
    is_set_ = true;
    *ptr_ = std::forward<U>(v);
    return *this;
  }

  template <typename U>
    requires(is_mutable && std::is_array_v<std::remove_reference_t<U>> &&
             std::assignable_from<detail::pointee_t<Ref>&,
                                  decltype(std::data(std::declval<U>()))>)
  auto operator=(U&& v) -> optional_field_ref& {
    is_set_ = true;
    *ptr_ = std::data(std::forward<U>(v));
    return *this;
  }

  auto operator+=(value_type const& v) -> optional_field_ref&
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    value() += v;
    return *this;
  }

  auto operator-=(value_type const& v) -> optional_field_ref&
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    value() -= v;
    return *this;
  }

  auto operator++() -> optional_field_ref&
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    ++value();
    return *this;
  }

  auto operator++(int) -> value_type
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    auto old = value_type(value());
    ++(*this);
    return old;
  }

  auto operator--() -> optional_field_ref&
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    --value();
    return *this;
  }

  auto operator--(int) -> value_type
    requires(is_mutable && detail::arithmetic_type<value_type>)
  {
    auto old = value_type(value());
    --(*this);
    return old;
  }

  void reset() noexcept
    requires is_mutable
  {
    *ptr_ = value_type{};
    is_set_ = false;
  }

  auto ensure() -> Ref
    requires is_mutable
  {
    if (!has_value()) {
      emplace();
    }
    return value();
  }

 private:
  std::add_pointer_t<detail::pointee_t<Ref>> ptr_;
  BitRef is_set_;
};

namespace detail {

template <typename T>
constexpr inline bool is_field_ref_v = false;

template <typename R>
constexpr inline bool is_field_ref_v<field_ref<R>> = true;

template <typename R, typename B>
constexpr inline bool is_field_ref_v<optional_field_ref<R, B>> = true;

template <typename T>
concept field_reference = is_field_ref_v<T>;

template <typename T>
constexpr inline bool is_std_optional_v = false;

template <typename T>
constexpr inline bool is_std_optional_v<std::optional<T>> = true;

template <typename T>
concept plain_comparison_value = !field_reference<T> && !is_std_optional_v<T> &&
                                 !std::same_as<T, std::nullopt_t>;

// Compare through const lvalues, including for rvalue field references.
// This neither copies nor moves the referenced value.
template <typename T>
auto comparison_value(T const& ref)
    -> std::remove_reference_t<decltype(*ref)> const& {
  return *ref;
}

template <typename T>
using comparison_value_t = decltype(comparison_value(std::declval<T const&>()));

template <typename L, typename R>
concept equality_comparable_values = requires(L const& lhs, R const& rhs) {
  { lhs == rhs } -> std::convertible_to<bool>;
};

template <typename L, typename R>
concept three_way_comparable_values = requires(L const& lhs, R const& rhs) {
  lhs <=> rhs;
  requires std::convertible_to<std::strong_ordering, decltype(lhs <=> rhs)>;
};

template <typename L, typename R>
  requires equality_comparable_values<comparison_value_t<L>,
                                      comparison_value_t<R>>
auto compare_equal(L const& lhs, R const& rhs) -> bool {
  if (lhs.has_value() && rhs.has_value()) {
    return std::equal_to<>{}(comparison_value(lhs), comparison_value(rhs));
  }
  return lhs.has_value() == rhs.has_value();
}

template <typename L, typename R>
  requires three_way_comparable_values<comparison_value_t<L>,
                                       comparison_value_t<R>>
auto compare_three_way(L const& lhs, R const& rhs)
    -> std::compare_three_way_result_t<comparison_value_t<L>,
                                       comparison_value_t<R>> {
  if (lhs.has_value() && rhs.has_value()) {
    return comparison_value(lhs) <=> comparison_value(rhs);
  }
  return lhs.has_value() <=> rhs.has_value();
}

} // namespace detail

// Both kinds of field reference share the same comparison rules.
// Except for std::optional, reversed operands use C++20 comparison rewriting.
template <detail::field_reference L, detail::field_reference R>
  requires detail::equality_comparable_values<detail::comparison_value_t<L>,
                                              detail::comparison_value_t<R>>
auto operator==(L const& lhs, R const& rhs) -> bool {
  return detail::compare_equal(lhs, rhs);
}

template <detail::field_reference L, detail::field_reference R>
  requires detail::three_way_comparable_values<detail::comparison_value_t<L>,
                                               detail::comparison_value_t<R>>
auto operator<=>(L const& lhs, R const& rhs) {
  return detail::compare_three_way(lhs, rhs);
}

// std::optional also defines comparisons against arbitrary values.
// Use explicitly typed overloads in both directions so those overloads cannot
// treat a field reference as a plain value, in particular when it is unset.
template <typename R, typename T>
  requires detail::equality_comparable_values<detail::pointee_t<R>, T>
auto operator==(field_ref<R> const& lhs, std::optional<T> const& rhs) -> bool {
  return detail::compare_equal(lhs, rhs);
}

template <typename R, typename T>
  requires detail::three_way_comparable_values<detail::pointee_t<R>, T>
auto operator<=>(field_ref<R> const& lhs, std::optional<T> const& rhs) {
  return detail::compare_three_way(lhs, rhs);
}

template <typename R, typename T>
  requires detail::equality_comparable_values<T, detail::pointee_t<R>>
auto operator==(std::optional<T> const& lhs, field_ref<R> const& rhs) -> bool {
  return detail::compare_equal(lhs, rhs);
}

template <typename R, typename T>
  requires detail::three_way_comparable_values<T, detail::pointee_t<R>>
auto operator<=>(std::optional<T> const& lhs, field_ref<R> const& rhs) {
  return detail::compare_three_way(lhs, rhs);
}

template <typename R, typename B, typename T>
  requires detail::equality_comparable_values<detail::pointee_t<R>, T>
auto operator==(optional_field_ref<R, B> const& lhs,
                std::optional<T> const& rhs) -> bool {
  return detail::compare_equal(lhs, rhs);
}

template <typename R, typename B, typename T>
  requires detail::three_way_comparable_values<detail::pointee_t<R>, T>
auto operator<=>(optional_field_ref<R, B> const& lhs,
                 std::optional<T> const& rhs) {
  return detail::compare_three_way(lhs, rhs);
}

template <typename R, typename B, typename T>
  requires detail::equality_comparable_values<T, detail::pointee_t<R>>
auto operator==(std::optional<T> const& lhs,
                optional_field_ref<R, B> const& rhs) -> bool {
  return detail::compare_equal(lhs, rhs);
}

template <typename R, typename B, typename T>
  requires detail::three_way_comparable_values<T, detail::pointee_t<R>>
auto operator<=>(std::optional<T> const& lhs,
                 optional_field_ref<R, B> const& rhs) {
  return detail::compare_three_way(lhs, rhs);
}

template <detail::field_reference L>
auto operator==(L const& lhs, std::nullopt_t) -> bool {
  return !lhs.has_value();
}

template <detail::field_reference L>
auto operator<=>(L const& lhs, std::nullopt_t) -> std::strong_ordering {
  return lhs.has_value() <=> false;
}

template <detail::field_reference L, detail::plain_comparison_value T>
  requires detail::equality_comparable_values<detail::comparison_value_t<L>, T>
auto operator==(L const& lhs, T const& rhs) -> bool {
  return lhs.has_value() &&
         std::equal_to<>{}(detail::comparison_value(lhs), rhs);
}

template <detail::field_reference L, detail::plain_comparison_value T>
  requires detail::three_way_comparable_values<detail::comparison_value_t<L>, T>
auto operator<=>(L const& lhs, T const& rhs)
    -> std::compare_three_way_result_t<detail::comparison_value_t<L>, T> {
  if (!lhs.has_value()) {
    return std::strong_ordering::less;
  }
  return detail::comparison_value(lhs) <=> rhs;
}

} // namespace dwarfs::thrift_lite
