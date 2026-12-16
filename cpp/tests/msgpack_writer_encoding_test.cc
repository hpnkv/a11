// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file
 * @brief
 *   The typed MsgpackWriter field writers encode exactly what JSON did.
 *
 * `MsgpackWriter` grew direct writers -- `PackUint`, `PackString`, `PackBinary`
 * and friends -- so the wire path could stop building a `nlohmann::json` value
 * and an intermediate `std::string` for every field it emits. That is only a
 * safe change if the bytes are identical, because the format is pinned across
 * four language implementations and A11 speaks it to peers it did not build.
 *
 * So each test here encodes the same value both ways and compares the bytes.
 * The interesting cases are the boundaries between MessagePack size classes --
 * fixint/uint8/uint16/uint32/uint64, fixstr/str8/str16, bin8/bin16, and the
 * negative-integer forms -- because picking a different class for the same
 * value
 * is legal MessagePack, decodes correctly, and is still a wire change.
 */

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include <absl/status/status_macros.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "a11/data/msgpack.h"

namespace a11::data {
namespace {

// What the old path produced: a JSON value through MsgpackWriter::Pack.
std::string ViaJson(const nlohmann::json& value) {
  MsgpackWriter writer;
  EXPECT_TRUE(writer.Pack(value).ok());
  return writer.TakeBytes();
}

TEST(MsgpackWriterEncodingTest, UnsignedIntegersMatchAcrossEverySizeClass) {
  const std::vector<std::uint64_t> values = {
      0, 1, 127, 128, 255, 256, 65535, 65536, 4294967295, 4294967296,
      // Plain literals, no digit separators: clang-format has been seen to read
      // 1'700'000'000'000'000 as character literals when reflowing this region.
      1700000000000000ULL,  // a microsecond timestamp, the real case
      std::numeric_limits<std::uint64_t>::max()};
  for (const std::uint64_t value : values) {
    MsgpackWriter writer;
    writer.PackUint(value);
    EXPECT_EQ(writer.TakeBytes(), ViaJson(nlohmann::json(value)))
        << "value " << value;
  }
}

TEST(MsgpackWriterEncodingTest, SignedIntegersMatchAcrossEverySizeClass) {
  const std::vector<std::int64_t> values = {
      0,
      1,
      127,
      128,
      -1,
      -32,
      -33,
      -128,
      -129,
      -32768,
      -32769,
      -2147483648LL,
      -2147483649LL,
      std::numeric_limits<std::int64_t>::min(),
      std::numeric_limits<std::int64_t>::max()};
  for (const std::int64_t value : values) {
    MsgpackWriter writer;
    writer.PackInt(value);
    EXPECT_EQ(writer.TakeBytes(), ViaJson(nlohmann::json(value)))
        << "value " << value;
  }
}

TEST(MsgpackWriterEncodingTest, StringsMatchAcrossEverySizeClass) {
  for (const size_t length :
       {size_t{0}, size_t{1}, size_t{31}, size_t{32}, size_t{255}, size_t{256},
        size_t{65535}, size_t{65536}}) {
    const std::string value(length, 'x');
    MsgpackWriter writer;
    ASSERT_TRUE(writer.PackString(value).ok());
    EXPECT_EQ(writer.TakeBytes(), ViaJson(nlohmann::json(value)))
        << "length " << length;
  }
}

TEST(MsgpackWriterEncodingTest, BinaryMatchesAcrossEverySizeClass) {
  for (const size_t length : {size_t{0}, size_t{1}, size_t{255}, size_t{256},
                              size_t{65535}, size_t{65536}}) {
    const std::string value(length, '\x7f');
    MsgpackWriter writer;
    ASSERT_TRUE(writer.PackBinary(value).ok());
    EXPECT_EQ(writer.TakeBytes(), ViaJson(Binary(value)))
        << "length " << length;
  }
}

TEST(MsgpackWriterEncodingTest, ShortPayloadsUseTheirActualHeaderSize) {
  std::string text;
  text.reserve(64);
  const size_t text_capacity = text.capacity();
  ASSERT_LT(text_capacity, 256u);
  MsgpackWriter text_writer(&text);
  ASSERT_TRUE(text_writer.PackString(std::string(text_capacity - 2, 'x')).ok());
  EXPECT_EQ(text.capacity(), text_capacity);

  std::string binary;
  binary.reserve(64);
  const size_t binary_capacity = binary.capacity();
  ASSERT_LT(binary_capacity, 256u);
  MsgpackWriter binary_writer(&binary);
  ASSERT_TRUE(
      binary_writer.PackBinary(std::string(binary_capacity - 2, 'x')).ok());
  EXPECT_EQ(binary.capacity(), binary_capacity);
}

TEST(MsgpackWriterEncodingTest, NilAndBooleansMatch) {
  MsgpackWriter nil;
  nil.PackNil();
  EXPECT_EQ(nil.TakeBytes(), ViaJson(nlohmann::json(nullptr)));

  MsgpackWriter yes;
  yes.PackBool(true);
  EXPECT_EQ(yes.TakeBytes(), ViaJson(nlohmann::json(true)));

  MsgpackWriter no;
  no.PackBool(false);
  EXPECT_EQ(no.TakeBytes(), ViaJson(nlohmann::json(false)));
}

TEST(MsgpackWriterEncodingTest, ArrayOfBinaryRecordsMatches) {
  // The shape WireMessage uses for its fragment and action lists: an array
  // header followed by one binary field per element.
  for (const size_t count :
       {size_t{0}, size_t{1}, size_t{15}, size_t{16}, size_t{17}}) {
    nlohmann::json array = nlohmann::json::array();
    MsgpackWriter writer;
    ASSERT_TRUE(writer.PackArrayHeader(count).ok());
    for (size_t index = 0; index < count; ++index) {
      const std::string element = "record-" + std::to_string(index);
      ASSERT_TRUE(writer.PackBinary(element).ok());
      array.push_back(Binary(element));
    }
    EXPECT_EQ(writer.TakeBytes(), ViaJson(array)) << "count " << count;
  }
}

TEST(MsgpackWriterEncodingTest, MapOfBinaryValuesMatches) {
  // The shape a ByteMap takes. nlohmann's object is ordered, so the direct
  // writer has to emit sorted keys to match it -- which is also what makes the
  // encoding deterministic, since a ByteMap is a hash map.
  for (const size_t count : {size_t{0}, size_t{1}, size_t{15}, size_t{16}}) {
    nlohmann::json object = nlohmann::json::object();
    MsgpackWriter writer;
    ASSERT_TRUE(writer.PackMapHeader(count).ok());
    for (size_t index = 0; index < count; ++index) {
      // Zero-padded so lexical and numeric order agree for this fixture.
      const std::string key =
          "k" + std::string(2 - std::to_string(index).size(), '0') +
          std::to_string(index);
      const std::string value = "v" + std::to_string(index);
      ASSERT_TRUE(writer.PackString(key).ok());
      ASSERT_TRUE(writer.PackBinary(value).ok());
      object[key] = Binary(value);
    }
    EXPECT_EQ(writer.TakeBytes(), ViaJson(object)) << "count " << count;
  }
}

TEST(MsgpackWriterEncodingTest, PackRecordMatchesEncodingThenEmbedding) {
  // PackRecord's whole purpose is to skip the intermediate buffer, so what it
  // must prove is that skipping it changes nothing.
  MsgpackWriter direct;
  ASSERT_TRUE(direct
                  .PackRecord([](MsgpackWriter* child) -> absl::Status {
                    ABSL_RETURN_IF_ERROR(child->PackString("node-1"));
                    child->PackUint(7);
                    return absl::OkStatus();
                  })
                  .ok());

  MsgpackWriter inner;
  ASSERT_TRUE(inner.PackString("node-1").ok());
  inner.PackUint(7);
  MsgpackWriter outer;
  ASSERT_TRUE(outer.PackBinary(inner.bytes()).ok());

  EXPECT_EQ(direct.TakeBytes(), outer.TakeBytes());
}

TEST(MsgpackWriterEncodingTest, PackRecordPropagatesFailure) {
  MsgpackWriter writer;
  const absl::Status status = writer.PackRecord([](MsgpackWriter*) {
    return absl::InvalidArgumentError("child failed");
  });
  EXPECT_TRUE(absl::IsInvalidArgument(status)) << status;
  // Nothing half-written: a failed child must not leave a binary header behind.
  EXPECT_TRUE(writer.bytes().empty());
}

TEST(MsgpackWriterEncodingTest, RejectsUnrepresentableCollectionLength) {
  if constexpr (sizeof(size_t) > sizeof(std::uint32_t)) {
    MsgpackWriter writer;
    writer.PackUint(1);
    const std::string before = writer.bytes();
    EXPECT_TRUE(absl::IsOutOfRange(
        writer.PackArrayHeader(std::numeric_limits<size_t>::max())));
    EXPECT_TRUE(absl::IsOutOfRange(
        writer.PackMapHeader(std::numeric_limits<size_t>::max())));
    EXPECT_EQ(writer.bytes(), before);
  }
}

TEST(MsgpackWriterEncodingTest, BorrowedBufferAppendsRatherThanReplaces) {
  std::string target = "existing";
  MsgpackWriter writer(&target);
  writer.PackUint(1);
  EXPECT_EQ(target, std::string("existing\x01", 9));
}

TEST(MsgpackWriterEncodingTest, FieldsMayBorrowTheGrowingOutput) {
  for (bool binary : {false, true}) {
    MsgpackWriter writer;
    ASSERT_TRUE(writer.PackString(std::string(500, 'x')).ok());
    auto borrowed = std::string_view(writer.bytes()).substr(1, 400);
    const auto copy = std::string(borrowed);
    MsgpackWriter expected;
    ASSERT_TRUE(expected.PackString(std::string(500, 'x')).ok());
    ASSERT_TRUE(binary ? expected.PackBinary(copy).ok()
                       : expected.PackString(copy).ok());
    ASSERT_TRUE(binary ? writer.PackBinary(borrowed).ok()
                       : writer.PackString(borrowed).ok());
    EXPECT_EQ(writer.bytes(), expected.bytes());
  }
}

}  // namespace
}  // namespace a11::data
