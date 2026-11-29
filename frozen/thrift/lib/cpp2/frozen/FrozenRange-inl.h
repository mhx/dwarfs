/*
 * SPDX-FileCopyrightText: Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * This file is derived from fbthrift and has been modified by
 * Marcus Holland-Moritz for use in dwarfs.
 */

#include <deque>
#include <ranges>

#include <dwarfs/container/basic_packed_int_vector.h>
#include <dwarfs/container/segmented_packed_int_vector.h>

namespace apache::thrift::frozen {

namespace detail {

// Only packed vectors opt in to bulk thawing via append_range().
template <class T>
inline constexpr bool is_bulk_thaw_packed_vector_v =
    requires { typename T::frozen_bulk_thaw_tag; };

template <
    ::dwarfs::container::packed_vector_value T,
    ::dwarfs::container::packed_vector_bit_width_strategy Strategy,
    typename Policy,
    typename GrowthPolicy>
inline constexpr bool is_bulk_thaw_packed_vector_v<
    ::dwarfs::container::
        basic_packed_int_vector<T, Strategy, Policy, GrowthPolicy>> = true;

template <::dwarfs::container::packed_vector_value T, size_t SegmentElements>
inline constexpr bool is_bulk_thaw_packed_vector_v<
    ::dwarfs::container::segmented_packed_int_vector<T, SegmentElements>> =
    true;

/**
 * Layout specialization for range types, excluding those covered by 'string'
 * type. Frozen arrays support random-access and iteration without thawing.
 */
template <class T, class Item>
struct ArrayLayout : public LayoutBase {
  using Base = LayoutBase;
  using LayoutSelf = ArrayLayout;

  static constexpr bool kMayRequirePerItemInspection = true;
  static constexpr bool kIsBlitLayout = is_blit_layout_v<Item>;
  static constexpr size_t kItemAlign = kIsBlitLayout ? alignof(Item) : 1;

  Field<size_t> distanceField;
  Field<size_t> countField;
  Field<Item> itemField;

  ArrayLayout()
      : distanceField(1, "distance"),
        countField(2, "count"),
        itemField(3, "item") {}

  FieldPosition maximize() {
    FieldPosition pos = startFieldPosition();
    pos = maximizeField(pos, distanceField);
    pos = maximizeField(pos, countField);
    maximizeField(FieldPosition(), itemField);
    return pos;
  }

  FieldPosition layout(LayoutRoot& root, const T& coll, LayoutPosition self) {
    return layoutRange(*this, root, coll, self);
  }

 protected:
  // Dispatch to the concrete range's item operations without keeping the
  // writer-only operations alive through the reader's layout vtable.
  template <class RangeLayout>
  static FieldPosition layoutRange(
      RangeLayout& layout,
      LayoutRoot& root,
      const T& coll,
      LayoutPosition self) {
    FieldPosition pos = layout.startFieldPosition();
    size_t n = coll.size();
    pos = root.layoutField(self, pos, layout.countField, n);
    if (!n) {
      return root.layoutField(self, pos, layout.distanceField, 0);
    }
    size_t itemBytes = layout.itemField.layout.size;
    size_t itemBits = itemBytes ? 0 : layout.itemField.layout.bits;
    size_t dist = root.layoutBytesDistance(
        self.start,
        itemBits ? (n * itemBits + 7) / 8 : n * itemBytes,
        kItemAlign);

    pos = root.layoutField(self, pos, layout.distanceField, dist);

    LayoutPosition write{self.start + dist, 0};
    FieldPosition writeStep(itemBytes, itemBits);
    return layout.layoutItems(root, coll, self, pos, write, writeStep);
  }

 public:
  FieldPosition layoutItems(
      LayoutRoot& root,
      const T& coll,
      LayoutPosition /* self */,
      FieldPosition pos,
      LayoutPosition write,
      FieldPosition writeStep) {
    // If the item layout is guaranteed to not change between passes, we can
    // skip the potentially expensive field layout step and reuse the layout
    // from the first pass.
    if constexpr (can_reuse_item_layout_v<Layout<Item>>) {
      if (root.pass() > 0 && itemField.layout.size == 0) {
        return pos;
      }
    }

    FieldPosition noField; // not really used
    for (const auto& it : coll) {
      root.layoutField(write, noField, this->itemField, it);
      write = write(writeStep);
    }

    return pos;
  }

  void freeze(FreezeRoot& root, const T& coll, FreezePosition self) const {
    freezeRange(*this, root, coll, self);
  }

 protected:
  template <class RangeLayout>
  static void freezeRange(
      const RangeLayout& layout,
      FreezeRoot& root,
      const T& coll,
      FreezePosition self) {
    size_t n = coll.size();
    root.freezeField(self, layout.countField, n);
    if (!n) {
      root.freezeField(self, layout.distanceField, 0);
      return;
    }
    size_t itemBytes = layout.itemField.layout.size;
    size_t itemBits = itemBytes ? 0 : layout.itemField.layout.bits;
    std::span<uint8_t> range;
    size_t dist;
    root.appendBytes(
        self.start,
        itemBits ? (n * itemBits + 7) / 8 : n * itemBytes,
        range,
        dist,
        kItemAlign);

    root.freezeField(self, layout.distanceField, dist);

    FreezePosition write{range.data(), 0};
    FieldPosition writeStep(itemBytes, itemBits);
    layout.freezeItems(root, coll, self, write, writeStep);
  }

 public:
  void freezeItems(
      FreezeRoot& root,
      const T& coll,
      FreezePosition /* self */,
      FreezePosition write,
      FieldPosition writeStep) const {
    for (const auto& it : coll) {
      root.freezeField(write, itemField, it);
      write = write(writeStep);
    }
  }

  void thaw(ViewPosition self, T& out) const {
    out.clear();
    auto v = view(self);

    if constexpr (is_bulk_thaw_packed_vector_v<T>) {
      auto values = std::views::iota(size_t{0}, v.size()) |
          std::views::transform([&v](auto const i) -> Item {
                      auto it = v.begin() + static_cast<ptrdiff_t>(i);
                      return it.thaw();
                    });
      out.append_range(values);
    } else {
      auto outIt = std::back_inserter(out);
      for (auto it = v.begin(); it != v.end(); ++it) {
        *outIt++ = it.thaw();
      }
    }
  }

  void inspectData(
      DataInspectionContext& context, DataPosition self) const override {
    Base::inspectData(context, self);

    const auto count = inspectDataFieldView(context, self, countField);
    if (count == 0) {
      return;
    }

    const auto dataOffset = inspectionDataOffset(context, self);

    const auto itemBytes = itemField.layout.size;
    const auto itemBits = itemBytes == 0 ? itemField.layout.bits : size_t{0};

    if (itemBytes == 0 && itemBits == 0) {
      context.requirePhysicalBytes(dataOffset, 0, "range data position");
      context.registerRegion(
          DataRegion{
              .layout = this,
              .kind = DataRegionKind::RangeItems,
              .objectPosition = self,
              .offset = dataOffset,
              .size = 0,
              .elementCount = count,
          },
          "range data");
      return;
    }

    size_t dataSize;
    if (itemBytes != 0) {
      dataSize = context.checkedMultiply(count, itemBytes, "range data");
    } else {
      const auto totalBits =
          context.checkedMultiply(count, itemBits, "range data");
      dataSize = totalBits / 8 + static_cast<size_t>(totalBits % 8 != 0);
    }

    context.requireLogicalBytes(dataOffset, dataSize, "range data");
    if constexpr (kIsBlitLayout) {
      context.requireAlignment(dataOffset, alignof(Item), "range data");
    }
    context.registerRegion(
        DataRegion{
            .layout = this,
            .kind = DataRegionKind::RangeItems,
            .objectPosition = self,
            .offset = dataOffset,
            .size = dataSize,
            .elementCount = count,
            .elementByteStride = itemBytes,
            .elementBitStride = itemBits,
        },
        "range data");

    if constexpr (may_require_per_item_inspection_v<Layout<Item>>) {
      for (size_t index = 0; index < count; ++index) {
        auto scope = context.pushIndex(index);
        const auto itemPosition =
            inspectionItemPosition(context, dataOffset, index);
        scope.setPosition(itemPosition);
        itemField.layout.inspectData(context, itemPosition);
      }
    }
  }

  std::string_view type_name() const final {
    return dwarfs::thrift_lite::type_name<T>;
  }

  void print(
      std::ostream& os,
      const LayoutPrintOptions& options = {},
      int level = 0) const override {
    LayoutBase::print(os, options, level);
    os << "range of " << dwarfs::thrift_lite::type_name<T>;
    distanceField.print(os, options, level + 1);
    countField.print(os, options, level + 1);
    itemField.print(os, options, level + 1);
  }

  FROZEN_SAVE_INLINE(FROZEN_SAVE_FIELD(distance) FROZEN_SAVE_FIELD(count)
                         FROZEN_SAVE_FIELD(item))

  FROZEN_LOAD_INLINE(FROZEN_LOAD_FIELD(distance, 1) FROZEN_LOAD_FIELD(count, 2)
                         FROZEN_LOAD_FIELD_OUT_OF_LINE(item, 3))

 protected:
  size_t inspectionDataOffset(
      DataInspectionContext& context, DataPosition self) const {
    const auto distance = inspectDataFieldView(context, self, distanceField);
    return context.checkedAdd(self.byteOffset, distance, "range data position");
  }

  DataPosition inspectionItemPosition(
      DataInspectionContext& context, size_t dataOffset, size_t index) const {
    if (itemField.layout.size != 0) {
      const auto itemOffset = context.checkedMultiply(
          index, itemField.layout.size, "range item position");
      return {
          context.checkedAdd(dataOffset, itemOffset, "range item position"), 0};
    }
    return {
        dataOffset,
        context.checkedMultiply(
            index, itemField.layout.bits, "range item bit position")};
  }

 public:
  /**
   * A view of a range, which produces views of items upon indexing or iterator
   * dereference
   */
  class View : public ViewBase<View, ArrayLayout, T> {
    using ItemView = Layout<Item>::View;
    class Iterator;

    static ViewPosition indexPosition(
        const byte* start, size_t i, const LayoutBase& itemLayout) {
      if (itemLayout.size) {
        return ViewPosition{start + itemLayout.size * i, 0};
      }
      return ViewPosition{start, itemLayout.bits * i};
    }

   public:
    using value_type = ItemView;
    using reference_type = ItemView;
    using iterator = Iterator;
    using const_iterator = Iterator;

    View() = default;
    View(const LayoutSelf* layout, ViewPosition self)
        : ViewBase<View, ArrayLayout, T>(layout, self) {
      thawField(self, layout->countField, count_);
      if (count_) {
        size_t dist;
        thawField(self, layout->distanceField, dist);
        data_ = self.start + dist;
      }
    }

    ItemView operator[](size_t index) const {
      assert(index < count_);
      return itemLayout().view(indexPosition(data_, index, itemLayout()));
    }

    ItemView at(size_t index) const {
      if (index < count_) {
        return (*this)[index];
      }
      throw std::out_of_range("index out of range");
    }

    ItemView front() const {
      assert(!empty());
      return (*this)[0];
    }

    ItemView back() const {
      assert(!empty());
      return (*this)[size() - 1];
    }

    const_iterator begin() const { return const_iterator(*this, 0); }

    const_iterator end() const { return const_iterator(*this); }

    size_t count() const { return count_; }

    bool empty() const { return !count_; }
    size_t size() const { return count_; }

    const Layout<Item>& itemLayout() const {
      return this->layout_->itemField.layout;
    }

    const byte* itemData() const { return data_; }

    size_t itemDataSize() const {
      const auto& layout = itemLayout();
      if (layout.size) {
        return count_ * layout.size;
      }
      const auto totalBits = count_ * layout.bits;
      return totalBits / 8 + static_cast<size_t>(totalBits % 8 != 0);
    }

    std::span<const Item> range() const
      requires kIsBlitLayout
    {
      static_assert(
          !std::is_floating_point_v<Item> ||
          std::endian::native == std::endian::little);
      // NOLINTBEGIN(bugprone-casting-through-void)
      auto data =
          reinterpret_cast<const Item*>(static_cast<void const*>(data_));
      // NOLINTEND(bugprone-casting-through-void)
      return {data, data + count_};
    }

   private:
    /**
     * Simple iterator on a range, with additional '.thaw()' member for thawing
     * a single member.
     */
    class Iterator {
     public:
      using difference_type = ptrdiff_t;
      using value_type = ItemView;
      using pointer = const value_type*;
      using reference = value_type;
      using iterator_category = std::random_access_iterator_tag;

      Iterator() = default;

      Iterator(const View& outer, size_t index)
          : outer_(outer), index_(index) {}

      explicit Iterator(const View& outer)
          : outer_(outer), index_(outer.count_) {}

      ItemView operator*() const {
        TL_CHECK(index_ < outer_.count_, "internal error");
        return outer_.itemLayout().view(position());
      }

      struct ArrowProxy {
        explicit ArrowProxy(ItemView item) : item_(std::move(item)) {}
        const ItemView* operator->() const { return &item_; }
        ItemView item_;
      };
      ArrowProxy operator->() const { return ArrowProxy(operator*()); }

      Item thaw() const {
        Item item;
        outer_.itemLayout().thaw(position(), item);
        return item;
      }

      ptrdiff_t operator-(const Iterator& other) const {
        return index_ - other.index_;
      }

      Iterator& operator++() {
        ++index_;
        return *this;
      }
      Iterator& operator+=(ptrdiff_t delta) {
        index_ += delta;
        return *this;
      }
      Iterator& operator--() {
        --index_;
        return *this;
      }
      Iterator& operator-=(ptrdiff_t delta) {
        index_ -= delta;
        return *this;
      }
      Iterator operator++(int) {
        Iterator ret(*this);
        ++*this;
        return ret;
      }
      Iterator operator--(int) {
        Iterator ret(*this);
        --*this;
        return ret;
      }
      Iterator operator+(ptrdiff_t delta) const {
        Iterator ret(*this);
        ret += delta;
        return ret;
      }
      Iterator operator-(ptrdiff_t delta) const {
        Iterator ret(*this);
        ret -= delta;
        return ret;
      }

      bool operator==(const Iterator& other) const {
        return index_ == other.index_;
      }

      bool operator!=(const Iterator& other) const { return !(*this == other); }

      bool operator<(const Iterator& other) const {
        return index_ < other.index_;
      }

      bool operator<=(const Iterator& other) const {
        return index_ <= other.index_;
      }

      bool operator>(const Iterator& other) const {
        return index_ > other.index_;
      }

      bool operator>=(const Iterator& other) const {
        return index_ >= other.index_;
      }

     private:
      ViewPosition position() const {
        return indexPosition(outer_.data_, index_, outer_.itemLayout());
      }

      View outer_;
      // NB: Begin/End addresses won't work with Frozen because of the
      // possibility of zero-byte items.
      size_t index_{0};
    };

    const byte* data_{nullptr};
    size_t count_{0};
  };

  View view(ViewPosition self) const { return View(this, self); }
};

} // namespace detail

template <class T>
struct Layout<T, std::enable_if_t<IsList<T>::value>>
    : public apache::thrift::frozen::detail::
          ArrayLayout<T, typename T::value_type> {};
} // namespace apache::thrift::frozen

THRIFT_DECLARE_TRAIT_TEMPLATE(IsList, std::vector)
THRIFT_DECLARE_TRAIT_TEMPLATE(IsList, std::deque)

namespace apache::thrift {

// this needs a bit of manual work due to the non-type template parameters
template <
    ::dwarfs::container::packed_vector_value T,
    ::dwarfs::container::packed_vector_bit_width_strategy BitWidthStrategy,
    typename Policy,
    typename GrowthPolicy>
struct IsList<
    ::dwarfs::container::
        basic_packed_int_vector<T, BitWidthStrategy, Policy, GrowthPolicy>>
    : std::true_type {};

template <
    ::dwarfs::container::packed_vector_value T,
    std::size_t SegmentElements>
struct IsList<
    ::dwarfs::container::segmented_packed_int_vector<T, SegmentElements>>
    : std::true_type {};

} // namespace apache::thrift
