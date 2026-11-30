/*
 * SPDX-FileCopyrightText: Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * This file is derived from fbthrift and has been modified by
 * Marcus Holland-Moritz for use in dwarfs.
 */

#include <algorithm>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <thrift/lib/cpp2/frozen/FrozenUtil.h>
#include <thrift/lib/cpp2/frozen/test/gen-cpp-lite/Example_layouts.h>
#include <thrift/lib/cpp2/frozen/test/gen-cpp-lite/Example_types.h>

#include <dwarfs/thrift_lite/compact_reader.h>
#include <dwarfs/thrift_lite/compact_writer.h>
#include <dwarfs/thrift_lite/debug_writer.h>

namespace {
using namespace apache::thrift;
using namespace apache::thrift::frozen;
using namespace apache::thrift::test;
using namespace testing;
using Fixed8 = apache::thrift::frozen::FixedSizeString<8>;
using Fixed2 = apache::thrift::frozen::FixedSizeString<2>;

template <class T>
std::string debugString(const T& x) {
  std::ostringstream oss;
  dwarfs::thrift_lite::debug_writer w(oss);
  x.write(w);
  return oss.str();
}

template <class T>
std::string toString(const T& x) {
  return debugString(x);
}
template <class T>
std::string toString(const Layout<T>& x) {
  std::ostringstream xStr;
  xStr << x;
  return xStr.str();
}

#define EXPECT_PRINTED_EQ(a, b) EXPECT_EQ(toString(a), toString(b))

EveryLayout stressValue2 = [] {
  EveryLayout x;
  *x.aBool() = true;
  *x.aInt() = 2;
  *x.aList() = {3, 5};
  *x.aSet() = {7, 11};
  *x.aHashSet() = {13, 17};
  *x.aMap() = {{19, 23}, {29, 31}};
  *x.aHashMap() = {{37, 41}, {43, 47}};
  x.optInt() = 53;
  *x.aFloat() = 59.61;
  x.optMap() = {{2, 4}, {3, 9}};
  return x;
}();

template <class T>
Layout<T>&& layout(const T& x, Layout<T>&& layout = Layout<T>()) {
  size_t size = LayoutRoot::layout(x, layout);
  (void)size;
  return std::move(layout);
}

template <class T>
Layout<T> layout(const T& x, size_t& size) {
  Layout<T> layout;
  size = LayoutRoot::layout(x, layout);
  return layout;
}

auto tom1 = [] {
  Pet1 max;
  *max.name() = "max";
  Pet1 ed;
  *ed.name() = "ed";
  Person1 tom;
  *tom.name() = "tom";
  *tom.height() = 1.82f;
  tom.age() = 30;
  tom.pets()->push_back(max);
  tom.pets()->push_back(ed);
  return tom;
}();
auto tom2 = [] {
  Pet2 max;
  *max.name() = "max";
  Pet2 ed;
  *ed.name() = "ed";
  Person2 tom;
  *tom.name() = "tom";
  *tom.weight() = 169;
  tom.age() = 30;
  tom.pets()->push_back(max);
  tom.pets()->push_back(ed);
  return tom;
}();

TEST(Frozen, EndToEnd) {
  auto view = freeze(tom1);
  EXPECT_EQ(*tom1.name(), view.name());
  ASSERT_TRUE(view.name_ref().has_value());
  EXPECT_EQ(*tom1.name(), *view.name_ref());
  ASSERT_TRUE(view.age().has_value());
  EXPECT_EQ(*tom1.age(), view.age().value());
  EXPECT_EQ(*tom1.height(), view.height());
  EXPECT_EQ(view.pets()[0].name(), *tom1.pets()[0].name());
  auto age = view.age().toStdOptional();
  static_assert(std::is_same_v<decltype(age), std::optional<int32_t>>);
  EXPECT_EQ(*tom1.age(), age.value());
  auto& pets = *tom1.pets();
  auto fpets = view.pets();
  ASSERT_EQ(pets.size(), fpets.size());
  for (size_t i = 0; i < tom1.pets()->size(); ++i) {
    EXPECT_EQ(*pets[i].name(), fpets[i].name());
  }
  Layout<Person1> layout;
  LayoutRoot::layout(tom1, layout);
  auto ttom = view.thaw();
  EXPECT_TRUE(ttom.name().has_value());
  EXPECT_PRINTED_EQ(tom1, ttom);
}

TEST(Frozen, LayoutAccess) {
  auto mapped = mapFrozen<Person1>(freezeToString(tom1));
  auto const& layout = mapped.getLayout();
  auto pets = mapped.pets();
  EXPECT_EQ(&layout.pets_layout(), &pets.getLayout());
  EXPECT_EQ(&pets.itemLayout(), &pets.front().getLayout());
  EXPECT_EQ(
      &pets.itemLayout().name_layout(), &pets.itemLayout().nameField.layout);
  EXPECT_GT(pets.itemLayout().name_layout().bits, 0u);
  EXPECT_EQ(pets.itemLayout().vegan_layout().bits, 0u);

  std::vector<std::string_view> names;
  pets.itemLayout().visitFields(
      [&](auto const& field) { names.emplace_back(field.name); });
  EXPECT_THAT(names, ElementsAre("name", "age", "vegan"));

  // The range's layout describes its items even when it is empty.
  auto empty = freeze(std::vector<Pet1>{});
  EXPECT_TRUE(empty.itemLayout().name_layout().empty());
  EXPECT_EQ(nullptr, empty.itemData());
  EXPECT_EQ(0u, empty.itemDataSize());
}

TEST(Frozen, Comparison) {
  EXPECT_EQ(frozenSize(tom1), frozenSize(tom2));
  auto view1 = freeze(tom1);
  auto view2 = freeze(tom2);
  // name is optional now, and was __isset=true, so we don't write it
  ASSERT_TRUE(view2.age().has_value());
  EXPECT_EQ(*tom2.age(), view2.age().value());
  EXPECT_EQ(*tom2.name(), view2.name());
  EXPECT_EQ(tom2.name()->size(), view2.name().size());
  auto ttom2 = view2.thaw();
  EXPECT_EQ(tom2, ttom2) << debugString(tom2) << debugString(ttom2);
}

TEST(Frozen, Compatibility) {
  // Make sure Person1 works well with Person2
  schema::MemorySchema schema;
  Layout<Person1> person1;

  size_t size = LayoutRoot::layout(tom1, person1);

  saveRoot(person1, schema);
  auto person2 = loadRoot<Person2>(schema);

  std::string storage(size, 'X');
  auto const bytes = make_mutable_byte_span(storage);
  auto freezeRange = std::span(bytes);

  ByteRangeFreezer::freeze(person1, tom1, freezeRange);
  auto view12 = person1.view({bytes.data(), 0});
  auto view21 = person2->view({bytes.data(), 0});
  EXPECT_EQ(view12.name(), view21.name());
  EXPECT_EQ(view12.age(), view21.age());
  EXPECT_TRUE(view12.height());
  EXPECT_DOUBLE_EQ(0.0, view21.weight());
  ASSERT_GE(view12.pets().size(), 2);
  EXPECT_EQ(view12.pets()[0].name(), view21.pets()[0].name());
  EXPECT_EQ(view12.pets()[1].name(), view21.pets()[1].name());
}

// It's important to make sure the hash function not change, other wise the
// existing indexed data will be messed up.
TEST(Frozen, HashCompatibility) {
  // int
  std::hash<int64_t> intHash;
  for (int64_t i = -10000; i < 10000; ++i) {
    EXPECT_EQ(Layout<int64_t>::hash(i), intHash(i));
  }

  // string
  using StrLayout = Layout<std::string>;
  using View = StrLayout::View;

  auto follyHash = [](const View v) -> size_t {
    return XXH3_64bits(v.data(), v.size());
  };

  std::vector<std::string> strs{
      "hello", "WOrld", "luckylook", "facebook", "Let it go!!"};
  for (auto&& s : strs) {
    View v(s);
    EXPECT_EQ(StrLayout::hash(v), follyHash(v));
  }
}

TEST(Frozen, EmbeddedSchema) {
  std::string storage;
  {
    schema::Schema schema;
    schema::MemorySchema memSchema;

    Layout<Person1> person1a;

    size_t size;
    size = LayoutRoot::layout(tom1, person1a);
    saveRoot(person1a, memSchema);

    schema::convert(memSchema, schema);

    std::vector<std::byte> buf;
    dwarfs::thrift_lite::compact_writer w(buf);
    schema.write(w);
    storage.assign(reinterpret_cast<const char*>(buf.data()), buf.size());

    size_t start = storage.size();
    storage.resize(size + storage.size());

    auto bytes = make_mutable_byte_span(storage).subspan(start);
    ByteRangeFreezer::freeze(person1a, tom1, bytes);
  }
  {
    schema::Schema schema;
    schema::MemorySchema memSchema;

    dwarfs::thrift_lite::compact_reader r(
        std::as_bytes(make_mutable_byte_span(storage)));
    schema.read(r);
    size_t start = r.consumed_bytes();

    schema::convert(std::move(schema), memSchema);

    auto person2 = loadRoot<Person2>(memSchema);

    auto bytes = make_mutable_byte_span(storage).subspan(start);
    auto view = person2->view({bytes.data(), 0});
    EXPECT_EQ(*tom1.name(), view.name());
    ASSERT_EQ(tom1.age().has_value(), view.age().has_value());
    if (auto age = tom1.age()) {
      EXPECT_EQ(*age, view.age().value());
    }
    EXPECT_EQ(*tom1.pets()[0].name(), view.pets()[0].name());
    EXPECT_EQ(*tom1.pets()[1].name(), view.pets()[1].name());
  }
}

TEST(Frozen, NoLayout) {
  ViewPosition null{nullptr, 0};

  EXPECT_FALSE(Layout<bool>().view(null));
  EXPECT_EQ(0, Layout<int>().view(null));
  EXPECT_EQ(0.0f, Layout<float>().view(null));
  EXPECT_EQ(
      apache::thrift::frozen::OptionalFieldView<int>(),
      Layout<std::optional<int>>().view(null));
  EXPECT_EQ(std::string(), Layout<std::string>().view(null));
  EXPECT_EQ(std::vector<int>(), Layout<std::vector<int>>().view(null).thaw());
  EXPECT_EQ(Person1(), Layout<Person1>().view(null).thaw());
  EXPECT_EQ(Pet1(), Layout<Pet1>().view(null).thaw());
  EXPECT_EQ(std::set<int>(), Layout<std::set<int>>().view(null).thaw());
  EXPECT_EQ(
      (std::map<int, int>()), (Layout<std::map<int, int>>().view(null).thaw()));

  Layout<Person1> emptyPersonLayout;
  std::array<uint8_t, 100> storage;
  auto bytes = std::span<uint8_t>(storage);
  EXPECT_THROW(
      ByteRangeFreezer::freeze(emptyPersonLayout, tom1, bytes),
      LayoutException);
}

template <class T>
void testMaxLayout(const T& value) {
  auto minLayout = Layout<T>();
  auto valLayout = minLayout;
  auto maxLayout = maximumLayout<T>();
  LayoutRoot::layout(value, valLayout);
  EXPECT_GT(valLayout.size, 0);
  ASSERT_GT(maxLayout.size, 0);
  std::array<uint8_t, 1000> storage;
  auto bytes = std::span<uint8_t>(storage);
  EXPECT_THROW(
      ByteRangeFreezer::freeze(minLayout, value, bytes), LayoutException);
  auto f = ByteRangeFreezer::freeze(maxLayout, value, bytes);
  auto check = f.thaw();
  EXPECT_EQ(value, check);
}

TEST(Frozen, MaxLayoutVector) {
  testMaxLayout(std::vector<int>{99, 24});
}

TEST(Frozen, MaxLayoutPairTree) {
  using std::make_pair;
  auto p1 = make_pair(5, 2.3);
  auto p2 = make_pair(4, p1);
  auto p3 = make_pair(3, p2);
  auto p4 = make_pair(2, p3);
  auto p5 = make_pair(1, p4);
  auto p6 = make_pair(0, p5);
  testMaxLayout(p6);
}

TEST(Frozen, MaxLayoutStress) {
  testMaxLayout(stressValue2);
}

TEST(Frozen, String) {
  std::string str = "Hello";
  auto fstr = freeze(str);
  EXPECT_EQ(str, std::string_view(fstr));
  EXPECT_EQ(std::string(), std::string_view(freeze(std::string())));
}

TEST(Frozen, VectorString) {
  std::vector<std::string> strs{"hello", "sara"};
  auto fstrs = freeze(strs);
  EXPECT_EQ(strs[0], fstrs[0]);
  EXPECT_EQ(strs[1], fstrs[1]);
  EXPECT_EQ(strs.size(), fstrs.size());
  std::vector<std::string> check;
}

TEST(Frozen, BigMap) {
  PlaceTest t;
  for (int i = 0; i < 1000; ++i) {
    auto& place = t.places()[i * i * i % 757368944];
    *place.name() = std::to_string(i);
    for (int j = 0; j < 200; ++j) {
      ++place.popularityByHour()[rand() % (24 * 7)];
    }
  }
  std::vector<std::byte> buf;
  dwarfs::thrift_lite::compact_writer w(buf);
  t.write(w);
  auto compactSize = buf.size();
  auto frozenSize = ::frozenSize(t);
  EXPECT_EQ(t, freeze(t).thaw());
  EXPECT_LT(frozenSize, compactSize * 0.7);
}
Tiny tiny1 = [] {
  Tiny obj;
  *obj.a() = "just a";
  return obj;
}();
Tiny tiny2 = [] {
  Tiny obj;
  *obj.a() = "two";
  *obj.b() = "set";
  return obj;
}();
Tiny tiny4 = [] {
  Tiny obj;
  *obj.a() = "four";
  *obj.b() = "itty";
  *obj.c() = "bitty";
  *obj.d() = "strings";
  return obj;
}();

TEST(Frozen, Tiny) {
  EXPECT_EQ(tiny4, freeze(tiny4).thaw());
  EXPECT_EQ(24, frozenSize(tiny4));
}

TEST(Frozen, SchemaSaving) {
  // calculate a layout
  Layout<EveryLayout> stressLayoutCalculated;
  EXPECT_GT(LayoutRoot::layout(stressValue2, stressLayoutCalculated), 0);

  // save it
  schema::MemorySchema schemaSaved;
  saveRoot(stressLayoutCalculated, schemaSaved);

  // reload it
  auto stressLayoutLoaded = loadRoot<EveryLayout>(schemaSaved);

  // make sure the two layouts are identical (via printing)
  EXPECT_PRINTED_EQ(stressLayoutCalculated, *stressLayoutLoaded);

  // make sure layouts round-trip
  schema::MemorySchema schemaLoaded;
  saveRoot(*stressLayoutLoaded, schemaLoaded);
  EXPECT_EQ(schemaSaved, schemaLoaded);
}

TEST(Frozen, Enum) {
  Person1 he, she;
  *he.gender() = Gender::Male;
  *she.gender() = Gender::Female;
  EXPECT_EQ(he, freeze(he).thaw());
  EXPECT_EQ(she, freeze(she).thaw());
}

TEST(Frozen, EnumAsKey) {
  EnumAsKeyTest thriftObj;
  thriftObj.enumSet()->insert(Gender::Male);
  thriftObj.enumMap()->emplace(Gender::Female, 1219);
  thriftObj.outsideEnumSet()->insert(Animal::DOG);
  thriftObj.outsideEnumMap()->emplace(Animal::CAT, 7779);

  auto frozenObj = freeze(thriftObj);
  EXPECT_THAT(frozenObj.enumSet(), Contains(Gender::Male));
  EXPECT_THAT(frozenObj.outsideEnumSet(), Contains(Animal::DOG));
  EXPECT_EQ(frozenObj.enumMap().at(Gender::Female), 1219);
  EXPECT_EQ(frozenObj.outsideEnumMap().at(Animal::CAT), 7779);
}

template <class T>
size_t frozenBits(const T& value) {
  Layout<T> layout;
  LayoutRoot::layout(value, layout);
  return layout.bits;
}

TEST(Frozen, Bool) {
  Pet1 meat, vegan, dunno;
  meat.vegan() = false;
  vegan.vegan() = true;
  // Always-empty optionals take 0 bits.
  // Sometimes-full optionals take >=1 bits.
  // Always-false bools take 0 bits.
  // Sometimes-true bools take 1 bits.
  // dunno => Nothing => 0 bits.
  // meat => Just(False) => 1 bit.
  // vegan => Just(True) => 2 bits.
  EXPECT_LT(frozenBits(dunno), frozenBits(meat));
  EXPECT_LT(frozenBits(meat), frozenBits(vegan));
  EXPECT_FALSE(*freeze(meat).vegan());
  EXPECT_TRUE(*freeze(vegan).vegan());
  EXPECT_FALSE(freeze(dunno).vegan().has_value());
  EXPECT_EQ(meat, freeze(meat).thaw());
  EXPECT_EQ(vegan, freeze(vegan).thaw());
  EXPECT_EQ(dunno, freeze(dunno).thaw());
}

TEST(Frozen, ThawPart) {
  auto f = freeze(tom1);
  EXPECT_EQ(f.pets()[0].name(), "max");
  EXPECT_EQ(f.pets()[1].name(), "ed");

  auto max = f.pets()[0].thaw();
  auto ed = f.pets()[1].thaw();
  EXPECT_EQ(typeid(max), typeid(Pet1));
  EXPECT_EQ(typeid(ed), typeid(Pet1));
  EXPECT_EQ(*max.name(), "max");
  EXPECT_EQ(*ed.name(), "ed");
}

TEST(Frozen, SchemaConversion) {
  schema::MemorySchema memSchema;
  schema::Schema schema;

  Layout<EveryLayout> stressLayoutCalculated;
  EXPECT_GT(LayoutRoot::layout(stressValue2, stressLayoutCalculated), 0);

  schema::MemorySchema schemaSaved;
  saveRoot(stressLayoutCalculated, schemaSaved);

  schema::convert(schemaSaved, schema);
  schema::convert(std::move(schema), memSchema);

  EXPECT_EQ(memSchema, schemaSaved);

  std::unordered_set<schema::MemorySchema> schemaSet;
  schemaSet.insert(memSchema);
  EXPECT_TRUE(schemaSet.contains(memSchema));
  EXPECT_FALSE(schemaSet.contains(schema::MemorySchema()));
  EXPECT_TRUE(schemaSet.contains(schemaSaved));
}

template <typename T>
class FrozenLayout : public testing::Test {
 protected:
  static T value() {
    if constexpr (std::is_same_v<T, EveryLayout>) {
      return stressValue2;
    } else if constexpr (std::is_same_v<T, Person1>) {
      return tom1;
    } else if constexpr (std::is_same_v<T, TestFixedSizeString>) {
      using namespace std::string_literals;
      TestFixedSizeString s;
      s.bytes8() = "01234567"s;
      s.bytes4() = "abcd"s;
      s.aMapToFreeze()[Fixed8("key1key1")] = "1"s;
      s.aMap()[Fixed8("key2key2")] = "2"s;
      return s;
    }
  }
};

TYPED_TEST_SUITE_P(FrozenLayout);

TYPED_TEST_P(FrozenLayout, Print) {
  Layout<TypeParam> layout;
  EXPECT_GT(LayoutRoot::layout(this->value(), layout), 0);

  {
    std::ostringstream oss;
    layout.print(oss);
    auto const& got = oss.str();
    EXPECT_THAT(got, testing::HasSubstr("@ bit "));
    EXPECT_THAT(got, testing::HasSubstr("@ offset "));
  }

  {
    Layout<TypeParam> empty;
    std::ostringstream oss;
    empty.print(oss);
    auto const& got = oss.str();
    EXPECT_THAT(got, testing::HasSubstr("empty"));
    EXPECT_THAT(got, testing::HasSubstr("@ start"));
    EXPECT_THAT(got, testing::Not(testing::HasSubstr("@ offset ")));
    EXPECT_THAT(got, testing::Not(testing::HasSubstr(" byte ")));
    EXPECT_THAT(got, testing::Not(testing::HasSubstr(" bit ")));
  }
}

REGISTER_TYPED_TEST_SUITE_P(FrozenLayout, Print);
using TypesToLayout =
    ::testing::Types<EveryLayout, Person1, TestFixedSizeString>;
INSTANTIATE_TYPED_TEST_SUITE_P(Frozen, FrozenLayout, TypesToLayout);

TEST(Frozen, FieldPrintPositionAndOptions) {
  apache::thrift::frozen::Field<int> field(1, "field");
  field.layout.schemaLayoutId = 42;

  auto check = [&](FieldPosition pos, const char* prefix) {
    field.pos = pos;
    for (bool includeIds : {false, true}) {
      LayoutPrintOptions options{.includeSchemaLayoutIds = includeIds};
      std::ostringstream actual;
      field.print(actual, options, 2);

      std::ostringstream expected;
      expected << prefix;
      field.layout.print(expected, options, 3);
      EXPECT_EQ(actual.str(), expected.str());
      EXPECT_EQ(
          actual.str().find("layout #42") != std::string::npos, includeIds);
    }
  };

  check(FieldPosition{}, "\n    field @ start");
  check(FieldPosition{8}, "\n    field @ offset 8");
  check(FieldPosition{0, 3}, "\n    field @ bit 3");
}

TEST(Frozen, ReusedLayoutForInlineScalarStructArrays) {
  static_assert(detail::can_reuse_item_layout_v<Layout<Ratio>>);
  static_assert(detail::can_reuse_item_layout_v<Layout<Nesting>>);
  static_assert(!detail::can_reuse_item_layout_v<Layout<Person1>>);

  std::vector<Nesting> input(513);
  for (int32_t i = 0; std::cmp_less(i, input.size()); ++i) {
    *input[i].a()->num() = i % 3 ? i : 0;
    *input[i].a()->denom() = i % 5 ? -i : 0;
    *input[i].b()->num() = i == 512 ? std::numeric_limits<int32_t>::min() : i;
    *input[i].b()->denom() = i == 511 ? std::numeric_limits<int32_t>::max() : 1;
  }

  auto frozen = freeze(input);
  EXPECT_EQ(input.size(), frozen.size());
  EXPECT_EQ(input, frozen.thaw());

  Layout<std::vector<Nesting>> reusable;
  std::vector<Nesting> small(8);
  LayoutRoot::layout(small, reusable);
  LayoutRoot::layout(input, reusable);
  Layout<std::vector<Nesting>> expected;
  LayoutRoot::layout(input, expected);
  EXPECT_EQ(reusable.itemField.layout.bits, expected.itemField.layout.bits);
}

TEST(Frozen, SparseSchema) {
  {
    auto l = layout(tiny1);
    schema::MemorySchema schema;
    saveRoot(l, schema);
    EXPECT_LE(schema.getLayouts().size(), 4);
  }
  {
    auto l = layout(tiny2);
    schema::MemorySchema schema;
    saveRoot(l, schema);
    EXPECT_LE(schema.getLayouts().size(), 7);
  }
}

TEST(Frozen, DedupedSchema) {
  {
    auto l = layout(tiny4);
    schema::MemorySchema schema;
    saveRoot(l, schema);
    EXPECT_LE(schema.getLayouts().size(), 7); // 13 layouts originally
  }
  {
    auto l = layout(stressValue2);
    schema::MemorySchema schema;
    saveRoot(l, schema);
    EXPECT_LE(schema.getLayouts().size(), 24); // 49 layouts originally
  }
}

TEST(Frozen, LoadedLayoutPrintsSchemaLayoutIds) {
  auto source = layout(tom1);
  EXPECT_THAT(toString(source), Not(HasSubstr("layout #")));

  schema::MemorySchema schema;
  saveRoot(source, schema);

  auto loaded = loadRoot<Person1>(schema);

  auto fieldLayoutId = [&](int16_t fieldId) {
    const auto& fields = schema.getRootLayout().getFields();
    const auto it =
        std::find_if(fields.begin(), fields.end(), [&](const auto& field) {
          return field.getId() == fieldId;
        });
    EXPECT_NE(it, fields.end());
    return it != fields.end() ? it->getLayoutId()
                              : LayoutBase::kNoSchemaLayoutId;
  };

  EXPECT_EQ(loaded->schemaLayoutId, schema.getRootLayoutId());
  EXPECT_EQ(loaded->nameField.layout.schemaLayoutId, fieldLayoutId(1));
  EXPECT_EQ(loaded->petsField.layout.schemaLayoutId, fieldLayoutId(4));
  EXPECT_EQ(toString(source), toString(*loaded));

  std::ostringstream annotated;
  loaded->print(annotated, LayoutPrintOptions{.includeSchemaLayoutIds = true});
  const auto printed = annotated.str();
  EXPECT_THAT(
      printed,
      HasSubstr("layout #" + std::to_string(schema.getRootLayoutId())));
  EXPECT_THAT(
      printed,
      HasSubstr(
          "layout #" +
          std::to_string(loaded->nameField.layout.schemaLayoutId)));

  annotated << *loaded;
  EXPECT_THAT(
      annotated.str().substr(printed.size()), Not(HasSubstr("layout #")));

  Layout<Person1> empty;
  EXPECT_EQ(empty.schemaLayoutId, LayoutBase::kNoSchemaLayoutId);
  std::ostringstream emptyPrinted;
  empty.print(emptyPrinted, LayoutPrintOptions{.includeSchemaLayoutIds = true});
  EXPECT_THAT(emptyPrinted.str(), Not(HasSubstr("layout #")));

  auto pairSource = layout(std::pair{3, 3});
  schema::MemorySchema pairSchema;
  saveRoot(pairSource, pairSchema);
  auto pairLoaded = loadRoot<std::pair<int, int>>(pairSchema);
  EXPECT_EQ(
      pairLoaded->firstField.layout.schemaLayoutId,
      pairLoaded->secondField.layout.schemaLayoutId);
}

TEST(Frozen, TypeHelpers) {
  auto f = freeze(tom1);
  View<Pet1> m = f.pets()[0];
  EXPECT_EQ(m.name(), "max");
}

TEST(Frozen, RangeTrivialRange) {
  auto data = std::vector<float>{3.0, 4.0, 5.0};
  auto view = freeze(data);
  [&]<std::endian Endian = std::endian::native>() {
    if constexpr (Endian == std::endian::little) {
      auto r = view.range();
      EXPECT_THAT(r, ElementsAreArray(data));
    } else {
      EXPECT_THAT(view, ElementsAreArray(data));
    }
  }();
}

TEST(Frozen, PaddingLayout) {
  using std::vector;
  // The 'distance' field of the vector<double> is small and sensitive to
  // padding adjustments. If actual distances are returned in
  // layoutBytesDistance instead of worst-case distances, the below structure
  // will successfully freeze at offset zero but fail at later offsets.
  vector<vector<vector<double>>> test(10);
  test.push_back({{1.0}});
  size_t size;
  auto testLayout = layout(test, size);
  for (size_t offset = 0; offset < 8; ++offset) {
    std::unique_ptr<byte[]> store(new byte[size + offset + 16]);
    auto bytes = std::span(store.get() + offset, size + 16);
    auto view = ByteRangeFreezer::freeze(testLayout, test, bytes);
    [&]<std::endian Endian = std::endian::native>() {
      if constexpr (Endian == std::endian::little) {
        auto range = view[10][0].range();
        EXPECT_EQ(range[0], 1.0);
        EXPECT_EQ(
            reinterpret_cast<intptr_t>(range.data()) % alignof(double), 0);
      } else {
        EXPECT_EQ(view[10][0][0], 1.0);
      }
    }();
  }
}

TEST(Frozen, Bundled) {
  using String = Bundled<std::string>;
  String s("Hello");

  EXPECT_EQ("Hello", s);
  EXPECT_FALSE(s.empty());
  EXPECT_EQ(nullptr, s.findFirstOfType<int>());

  s.hold(47);
  s.hold(11);

  EXPECT_EQ(47, *s.findFirstOfType<int>());
  EXPECT_EQ(nullptr, s.findFirstOfType<std::string>());
}

TEST(Frozen, TrivialCopyable) {
  TriviallyCopyableStruct s;
  s.field() = 42;
  auto view = freeze(s);
  EXPECT_EQ(view.field(), 42);
}

MATCHER(PairStrEq, "") {
  *result_listener << std::get<0>(arg).first << ", " << std::get<0>(arg).second
                   << ", vs " << std::get<1>(arg).first << ", "
                   << std::get<1>(arg).second;
  return std::get<0>(arg).first == std::get<1>(arg).first &&
      std::get<0>(arg).second == std::get<1>(arg).second;
}

TEST(Frozen, FixedSizeString) {
  using namespace std::string_literals;
  // Good example.
  {
    TestFixedSizeString s;
    s.bytes8() = "01234567"s;
    // bytes4 field is optional and can be unset.
    auto view = freeze(s);
    ASSERT_TRUE(view.bytes8_ref().has_value());
    EXPECT_EQ(view.bytes8_ref()->toString(), "01234567");
  }
  // Good example.
  {
    TestFixedSizeString s;
    s.bytes8() = "01234567"s;
    s.bytes4() = "0123"s;
    auto view = freeze(s);
    ASSERT_TRUE(view.bytes8_ref().has_value());
    EXPECT_EQ(view.bytes8_ref()->toString(), "01234567");
    ASSERT_TRUE(view.bytes4().has_value());
    EXPECT_EQ(view.bytes4()->toString(), "0123");
  }
  // Throws if an unqualified FixedSizeString field is unset.
  {
    TestFixedSizeString s;
    s.bytes4() = "0123"s;
    // bytes8 field is unqualified and must be set.
    EXPECT_THROW(
        [&s]() { auto view = freeze(s); }(),
        apache::thrift::frozen::detail::FixedSizeMismatchException);
  }
  // Throws if a FixedSizeString field doesn't have the expected size.
  {
    EXPECT_THROW(
        []() {
          TestFixedSizeString s;
          s.bytes8() = "01234567"s;
          s.bytes4() = "0"s;
          auto view = freeze(s);
        }(),
        apache::thrift::frozen::detail::FixedSizeMismatchException);
    EXPECT_THROW(
        []() {
          TestFixedSizeString s;
          s.bytes8() = "0"s;
          s.bytes4() = "0123"s;
          auto view = freeze(s);
        }(),
        apache::thrift::frozen::detail::FixedSizeMismatchException);
  }
  // Tests FixedSizeString as both the key_type and the value_type in a hashmap.
  {
    TestFixedSizeString s;
    s.bytes8() = "01234567"s;
    std::unordered_map<std::string, std::string> rawMap = {
        {"76543210", "ab"},
        {"12345670", "cd"},
        {"hellosnw", "ef"},
        {"facebook", "hi"},
    };
    for (const auto& [key, val] : rawMap) {
      s.aMapToFreeze()[apache::thrift::frozen::FixedSizeString<8>(key)] = val;
      s.aMap()[apache::thrift::frozen::FixedSizeString<8>(key)] = val;
    }

    // Tests aMap before serialization.
    {
      EXPECT_THAT(*s.aMap(), testing::UnorderedPointwise(PairStrEq(), rawMap));
      auto iter = s.aMap()->find(Fixed8("hellosnw"));
      ASSERT_NE(iter, s.aMap()->end());
      EXPECT_THAT(
          *iter,
          testing::Pair(
              testing::Eq(Fixed8("hellosnw")), testing::Eq(Fixed2("ef"))));
    }

    auto view = freeze(s);

    auto extractToUnorderedMap = [](const auto& frozenMap) {
      std::unordered_map<std::string, std::string> result;
      for (auto iter = frozenMap.begin(); iter != frozenMap.end(); ++iter) {
        result[iter->first().toString()] = iter->second().toString();
      }
      return result;
    };

    ASSERT_TRUE(view.aMap_ref().has_value());
    EXPECT_THAT(
        extractToUnorderedMap(*view.aMap_ref()),
        testing::UnorderedElementsAreArray(rawMap.begin(), rawMap.end()));
    ASSERT_TRUE(view.aMapToFreeze_ref().has_value());
    EXPECT_THAT(
        extractToUnorderedMap(*view.aMapToFreeze_ref()),
        testing::UnorderedElementsAreArray(rawMap.begin(), rawMap.end()));

    {
      std::string key = "hellosnw";
      auto iter = view.aMap_ref()->find(make_byte_span(key));
      ASSERT_NE(iter, view.aMap_ref()->end());
      EXPECT_EQ(iter->first().toString(), "hellosnw");
      EXPECT_EQ(iter->second().toString(), "ef");
    }
  }
}

TEST(Frozen, EmptyStruct) {
  Empty s;
  auto view = freeze(s);
  (void)view;
}

#if 0
TEST(Frozen, Excluded) {
  ContainsExcluded excludedUnset;
  ContainsExcluded excludedSet;
  excludedSet.excluded().ensure();
  (void)freeze(excludedUnset);
  EXPECT_THROW(freeze(excludedSet), LayoutExcludedException);
}
#endif

} // namespace
