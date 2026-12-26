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

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <absl/status/status_macros.h>
#include <absl/strings/cord.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "a11/data/msgpack.h"
#include "a11/io/bytes.h"
#include "a11/status.h"

namespace a11::data {
namespace {

// What the old path produced: a JSON value through MsgpackWriter::Pack.
std::string ViaJson(const nlohmann::json& value) {
  auto writer = MsgpackWriter::Create();
  EXPECT_TRUE(writer.ok()) << writer.status();
  EXPECT_TRUE(writer->Pack(value).ok());
  return writer->TakeBytes();
}

TEST(MsgpackWriterEncodingTest, UnsignedIntegersMatchAcrossEverySizeClass) {
  const std::vector<std::uint64_t> values = {
      0, 1, 127, 128, 255, 256, 65535, 65536, 4294967295, 4294967296,
      // Plain literals, no digit separators: clang-format has been seen to read
      // 1'700'000'000'000'000 as character literals when reflowing this region.
      1700000000000000ULL,  // a microsecond timestamp, the real case
      std::numeric_limits<std::uint64_t>::max()};
  for (const std::uint64_t value : values) {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok()) << writer.status();
    writer->PackUint(value);
    EXPECT_EQ(writer->TakeBytes(), ViaJson(nlohmann::json(value)))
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
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok()) << writer.status();
    writer->PackInt(value);
    EXPECT_EQ(writer->TakeBytes(), ViaJson(nlohmann::json(value)))
        << "value " << value;
  }
}

TEST(MsgpackWriterEncodingTest, StringsMatchAcrossEverySizeClass) {
  for (const size_t length :
       {size_t{0}, size_t{1}, size_t{31}, size_t{32}, size_t{255}, size_t{256},
        size_t{65535}, size_t{65536}}) {
    const std::string value(length, 'x');
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok()) << writer.status();
    ASSERT_TRUE(writer->PackString(value).ok());
    EXPECT_EQ(writer->TakeBytes(), ViaJson(nlohmann::json(value)))
        << "length " << length;
  }
}

TEST(MsgpackWriterEncodingTest, BinaryMatchesAcrossEverySizeClass) {
  for (const size_t length : {size_t{0}, size_t{1}, size_t{255}, size_t{256},
                              size_t{65535}, size_t{65536}}) {
    const std::string value(length, '\x7f');
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok()) << writer.status();
    ASSERT_TRUE(writer->PackBinary(value).ok());
    EXPECT_EQ(writer->TakeBytes(), ViaJson(Binary(value)))
        << "length " << length;
  }
}

TEST(MsgpackWriterEncodingTest, ShortPayloadsUseTheirActualHeaderSize) {
  std::string text;
  text.reserve(64);
  const size_t text_capacity = text.capacity();
  ASSERT_LT(text_capacity, 256u);
  auto text_writer = MsgpackWriter::Create(&text);
  ASSERT_TRUE(text_writer.ok()) << text_writer.status();
  ASSERT_TRUE(
      text_writer->PackString(std::string(text_capacity - 2, 'x')).ok());
  EXPECT_EQ(text.capacity(), text_capacity);

  std::string binary;
  binary.reserve(64);
  const size_t binary_capacity = binary.capacity();
  ASSERT_LT(binary_capacity, 256u);
  auto binary_writer = MsgpackWriter::Create(&binary);
  ASSERT_TRUE(binary_writer.ok()) << binary_writer.status();
  ASSERT_TRUE(
      binary_writer->PackBinary(std::string(binary_capacity - 2, 'x')).ok());
  EXPECT_EQ(binary.capacity(), binary_capacity);
}

TEST(MsgpackWriterEncodingTest, NilAndBooleansMatch) {
  auto nil = MsgpackWriter::Create();
  ASSERT_TRUE(nil.ok()) << nil.status();
  nil->PackNil();
  EXPECT_EQ(nil->TakeBytes(), ViaJson(nlohmann::json(nullptr)));

  auto yes = MsgpackWriter::Create();
  ASSERT_TRUE(yes.ok()) << yes.status();
  yes->PackBool(true);
  EXPECT_EQ(yes->TakeBytes(), ViaJson(nlohmann::json(true)));

  auto no = MsgpackWriter::Create();
  ASSERT_TRUE(no.ok()) << no.status();
  no->PackBool(false);
  EXPECT_EQ(no->TakeBytes(), ViaJson(nlohmann::json(false)));
}

TEST(MsgpackWriterEncodingTest, ArrayOfBinaryRecordsMatches) {
  // The shape WireMessage uses for its fragment and action lists: an array
  // header followed by one binary field per element.
  for (const size_t count :
       {size_t{0}, size_t{1}, size_t{15}, size_t{16}, size_t{17}}) {
    nlohmann::json array = nlohmann::json::array();
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok()) << writer.status();
    ASSERT_TRUE(writer->PackArrayHeader(count).ok());
    for (size_t index = 0; index < count; ++index) {
      const std::string element = "record-" + std::to_string(index);
      ASSERT_TRUE(writer->PackBinary(element).ok());
      array.push_back(Binary(element));
    }
    EXPECT_EQ(writer->TakeBytes(), ViaJson(array)) << "count " << count;
  }
}

TEST(MsgpackWriterEncodingTest, MapOfBinaryValuesMatches) {
  // The shape a ByteMap takes. nlohmann's object is ordered, so the direct
  // writer has to emit sorted keys to match it -- which is also what makes the
  // encoding deterministic, since a ByteMap is a hash map.
  for (const size_t count : {size_t{0}, size_t{1}, size_t{15}, size_t{16}}) {
    nlohmann::json object = nlohmann::json::object();
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok()) << writer.status();
    ASSERT_TRUE(writer->PackMapHeader(count).ok());
    for (size_t index = 0; index < count; ++index) {
      // Zero-padded so lexical and numeric order agree for this fixture.
      const std::string key =
          "k" + std::string(2 - std::to_string(index).size(), '0') +
          std::to_string(index);
      const std::string value = "v" + std::to_string(index);
      ASSERT_TRUE(writer->PackString(key).ok());
      ASSERT_TRUE(writer->PackBinary(value).ok());
      object[key] = Binary(value);
    }
    EXPECT_EQ(writer->TakeBytes(), ViaJson(object)) << "count " << count;
  }
}

TEST(MsgpackWriterEncodingTest, PackRecordMatchesEncodingThenEmbedding) {
  // PackRecord's whole purpose is to skip the intermediate buffer, so what it
  // must prove is that skipping it changes nothing.
  auto direct = MsgpackWriter::Create();
  ASSERT_TRUE(direct.ok()) << direct.status();
  ASSERT_TRUE(direct
                  ->PackRecord([](MsgpackWriter* child) -> absl::Status {
                    ABSL_RETURN_IF_ERROR(child->PackString("node-1"));
                    child->PackUint(7);
                    return absl::OkStatus();
                  })
                  .ok());

  auto inner = MsgpackWriter::Create();
  ASSERT_TRUE(inner.ok()) << inner.status();
  ASSERT_TRUE(inner->PackString("node-1").ok());
  inner->PackUint(7);
  auto outer = MsgpackWriter::Create();
  ASSERT_TRUE(outer.ok()) << outer.status();
  ASSERT_TRUE(outer->PackBinary(inner->bytes()).ok());

  EXPECT_EQ(direct->TakeBytes(), outer->TakeBytes());
}

TEST(MsgpackWriterEncodingTest, PackRecordPropagatesFailure) {
  auto writer = MsgpackWriter::Create();
  ASSERT_TRUE(writer.ok()) << writer.status();
  const absl::Status status = writer->PackRecord([](MsgpackWriter*) {
    return absl::InvalidArgumentError("child failed");
  });
  EXPECT_TRUE(absl::IsInvalidArgument(status)) << status;
  // Nothing half-written: a failed child must not leave a binary header behind.
  EXPECT_TRUE(writer->bytes().empty());
}

TEST(MsgpackWriterEncodingTest, RejectsUnrepresentableCollectionLength) {
  if constexpr (sizeof(size_t) > sizeof(std::uint32_t)) {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok()) << writer.status();
    writer->PackUint(1);
    const std::string before = writer->bytes();
    EXPECT_TRUE(absl::IsOutOfRange(
        writer->PackArrayHeader(std::numeric_limits<size_t>::max())));
    EXPECT_TRUE(absl::IsOutOfRange(
        writer->PackMapHeader(std::numeric_limits<size_t>::max())));
    EXPECT_EQ(writer->bytes(), before);
  }
}

TEST(MsgpackWriterEncodingTest, BorrowedBufferAppendsRatherThanReplaces) {
  std::string target = "existing";
  auto writer = MsgpackWriter::Create(&target);
  ASSERT_TRUE(writer.ok()) << writer.status();
  writer->PackUint(1);
  EXPECT_EQ(target, std::string("existing\x01", 9));
}

TEST(MsgpackWriterEncodingTest, FieldsMayBorrowTheGrowingOutput) {
  for (bool binary : {false, true}) {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok()) << writer.status();
    ASSERT_TRUE(writer->PackString(std::string(500, 'x')).ok());
    auto borrowed = std::string_view(writer->bytes()).substr(1, 400);
    const auto copy = std::string(borrowed);
    auto expected = MsgpackWriter::Create();
    ASSERT_TRUE(expected.ok()) << expected.status();
    ASSERT_TRUE(expected->PackString(std::string(500, 'x')).ok());
    ASSERT_TRUE(binary ? expected->PackBinary(copy).ok()
                       : expected->PackString(copy).ok());
    ASSERT_TRUE(binary ? writer->PackBinary(borrowed).ok()
                       : writer->PackString(borrowed).ok());
    EXPECT_EQ(writer->bytes(), expected->bytes());
  }
}

TEST(MsgpackReaderTypedTest, ReadStringViewIsZeroCopyAcrossSizeClasses) {
  for (const size_t length : {size_t{0}, size_t{1}, size_t{31}, size_t{32},
                              size_t{255}, size_t{256}, size_t{65536}}) {
    const std::string text(length, 'a');
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok());
    ASSERT_TRUE(writer->PackString(text).ok());
    const std::string encoded = writer->TakeBytes();

    MsgpackReader reader(encoded);
    const auto view = reader.ReadStringView();
    ASSERT_TRUE(view.ok()) << view.status();
    EXPECT_EQ(*view, text);
    if (!text.empty()) {
      EXPECT_GE(view->data(), encoded.data());
      EXPECT_LT(view->data(), encoded.data() + encoded.size());
    }
    EXPECT_TRUE(reader.EnsureFullyConsumed().ok());
  }

  // Wrong type and truncated inputs fail and leave the cursor untouched.
  const std::string integer_bytes("\x05", 1);
  MsgpackReader wrong_type(integer_bytes);
  EXPECT_TRUE(absl::IsInvalidArgument(wrong_type.ReadStringView().status()));
  EXPECT_EQ(wrong_type.position(), 0u);

  const std::string truncated(
      "\xa5"
      "abc",
      4);
  MsgpackReader truncated_reader(truncated);
  EXPECT_TRUE(
      absl::IsInvalidArgument(truncated_reader.ReadStringView().status()));
  EXPECT_EQ(truncated_reader.position(), 0u);
}

TEST(MsgpackReaderTypedTest, ReadUintHandlesUnsignedAndNonNegativeSignedForms) {
  const std::vector<std::uint64_t> values = {
      0,
      1,
      127,
      128,
      255,
      256,
      65535,
      65536,
      4294967295ULL,
      4294967296ULL,
      std::numeric_limits<std::uint64_t>::max()};
  for (const std::uint64_t value : values) {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok());
    writer->PackUint(value);
    const std::string encoded = writer->TakeBytes();
    MsgpackReader reader(encoded);
    const auto decoded = reader.ReadUint();
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    EXPECT_EQ(*decoded, value);
    EXPECT_TRUE(reader.EnsureFullyConsumed().ok());
  }

  // Forced signed encodings of non-negative values (int8, int16, int32, int64).
  const std::string forced_signed =
      std::string("\xd0\x07", 2) + std::string("\xd1\x01\x00", 3) +
      std::string("\xd2\x00\x01\x00\x00", 5) +
      std::string("\xd3\x00\x00\x00\x00\x00\x00\x00\x2a", 9);
  MsgpackReader reader(forced_signed);
  EXPECT_EQ(*reader.ReadUint(), 7u);
  EXPECT_EQ(*reader.ReadUint(), 256u);
  EXPECT_EQ(*reader.ReadUint(), 65536u);
  EXPECT_EQ(*reader.ReadUint(), 42u);
  EXPECT_TRUE(reader.EnsureFullyConsumed().ok());

  // Negative values and wrong types are rejected without advancing cursor.
  for (const std::string& bad :
       {std::string("\xff", 1), std::string("\xd0\x80", 2),
        std::string("\xd1\x80\x00", 3), std::string("\xd2\x80\x00\x00\x00", 5),
        std::string("\xd3\x80\x00\x00\x00\x00\x00\x00\x00", 9),
        std::string("\xc0", 1), std::string("\xc3", 1),
        std::string("\xce\x00\x01", 3)}) {
    MsgpackReader bad_reader(bad);
    EXPECT_TRUE(absl::IsInvalidArgument(bad_reader.ReadUint().status()));
    EXPECT_EQ(bad_reader.position(), 0u);
  }
}

TEST(MsgpackReaderTypedTest, ReadIntHandlesSignedAndBoundedUnsignedForms) {
  const std::vector<std::int64_t> values = {
      0,
      1,
      127,
      128,
      65535,
      65536,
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
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok());
    writer->PackInt(value);
    const std::string encoded = writer->TakeBytes();
    MsgpackReader reader(encoded);
    const auto decoded = reader.ReadInt();
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    EXPECT_EQ(*decoded, value);
    EXPECT_TRUE(reader.EnsureFullyConsumed().ok());
  }

  // uint64 exceeding int64::max() is rejected with OutOfRange.
  auto overflow_writer = MsgpackWriter::Create();
  ASSERT_TRUE(overflow_writer.ok());
  overflow_writer->PackUint(std::numeric_limits<std::uint64_t>::max());
  const std::string overflow_bytes = overflow_writer->TakeBytes();
  MsgpackReader overflow_reader(overflow_bytes);
  EXPECT_TRUE(absl::IsOutOfRange(overflow_reader.ReadInt().status()));
  EXPECT_EQ(overflow_reader.position(), 0u);
}

TEST(MsgpackReaderTypedTest, ReadBoolTryReadNilAndContainerLengths) {
  auto writer = MsgpackWriter::Create();
  ASSERT_TRUE(writer.ok());
  writer->PackNil();
  writer->PackBool(true);
  writer->PackBool(false);
  ASSERT_TRUE(writer->PackMapHeader(2).ok());
  ASSERT_TRUE(writer->PackString("a").ok());
  writer->PackUint(1);
  ASSERT_TRUE(writer->PackString("b").ok());
  writer->PackUint(2);
  const std::string encoded = writer->TakeBytes();

  MsgpackReader reader(encoded);
  EXPECT_TRUE(reader.TryReadNil());
  EXPECT_FALSE(reader.TryReadNil());
  EXPECT_EQ(*reader.ReadBool(), true);
  EXPECT_EQ(*reader.ReadBool(), false);
  EXPECT_EQ(*reader.ReadMapLength(), 2u);
  EXPECT_EQ(*reader.ReadStringView(), "a");
  EXPECT_EQ(*reader.ReadUint(), 1u);
  EXPECT_EQ(*reader.ReadStringView(), "b");
  EXPECT_EQ(*reader.ReadUint(), 2u);
  EXPECT_FALSE(reader.TryReadNil());
  EXPECT_TRUE(reader.EnsureFullyConsumed().ok());

  // Adversarial huge array32 / map32 headers on tiny buffers are rejected
  // cleanly without allocating.
  const std::string huge_array("\xdd\xff\xff\xff\xff", 5);
  MsgpackReader array_reader(huge_array);
  EXPECT_TRUE(absl::IsInvalidArgument(array_reader.ReadArrayLength().status()));
  EXPECT_EQ(array_reader.position(), 0u);

  const std::string huge_map("\xdf\xff\xff\xff\xff", 5);
  MsgpackReader map_reader(huge_map);
  EXPECT_TRUE(absl::IsInvalidArgument(map_reader.ReadMapLength().status()));
  EXPECT_EQ(map_reader.position(), 0u);
}

TEST(MsgpackStatusTest, FastPathMatchesWireFormatAndHandlesNilAndPayloads) {
  for (const absl::Status& status :
       {absl::OkStatus(), absl::InvalidArgumentError("bad field"),
        absl::DeadlineExceededError(""),
        absl::ResourceExhaustedError(std::string(300, 'z'))}) {
    const auto packed = PackStatus(status);
    ASSERT_TRUE(packed.ok()) << packed.status();

    // Must be byte-for-byte identical to the JSON-encoded 3-field record.
    auto expected_writer = MsgpackWriter::Create();
    ASSERT_TRUE(expected_writer.ok());
    ASSERT_TRUE(expected_writer->Pack(static_cast<int>(status.code())).ok());
    ASSERT_TRUE(expected_writer->Pack(std::string(status.message())).ok());
    ASSERT_TRUE(expected_writer->Pack(nlohmann::json::array()).ok());
    EXPECT_EQ(*packed, expected_writer->TakeBytes());

    const auto unpacked = UnpackStatus(*packed);
    ASSERT_TRUE(unpacked.ok()) << unpacked.status();
    EXPECT_EQ(*unpacked, status);
  }

  // UnpackStatus also accepts nil as empty details.
  auto nil_details = MsgpackWriter::Create();
  ASSERT_TRUE(nil_details.ok());
  nil_details->PackInt(static_cast<int>(absl::StatusCode::kNotFound));
  ASSERT_TRUE(nil_details->PackString("missing").ok());
  nil_details->PackNil();
  const auto from_nil = UnpackStatus(nil_details->bytes());
  ASSERT_TRUE(from_nil.ok()) << from_nil.status();
  EXPECT_EQ(*from_nil, absl::NotFoundError("missing"));

  // Non-empty payload slow path still round-trips cleanly.
  absl::Status with_payload = absl::FailedPreconditionError("needs setup");
  with_payload.SetPayload("example/info", absl::Cord("details"));
  const auto packed_payload = PackStatus(with_payload);
  ASSERT_TRUE(packed_payload.ok()) << packed_payload.status();
  const auto unpacked_payload = UnpackStatus(*packed_payload);
  ASSERT_TRUE(unpacked_payload.ok()) << unpacked_payload.status();
  EXPECT_EQ(*unpacked_payload, with_payload);

  // Reject out-of-range status codes, non-object details, and trailing bytes.
  auto bad_code = MsgpackWriter::Create();
  ASSERT_TRUE(bad_code.ok());
  bad_code->PackUint(std::numeric_limits<std::uint64_t>::max());
  ASSERT_TRUE(bad_code->PackString("overflow").ok());
  ASSERT_TRUE(bad_code->PackArrayHeader(0).ok());
  EXPECT_TRUE(
      absl::IsInvalidArgument(UnpackStatus(bad_code->bytes()).status()));

  auto bad_detail = MsgpackWriter::Create();
  ASSERT_TRUE(bad_detail.ok());
  bad_detail->PackInt(static_cast<int>(absl::StatusCode::kInternal));
  ASSERT_TRUE(bad_detail->PackString("boom").ok());
  ASSERT_TRUE(bad_detail->PackArrayHeader(1).ok());
  bad_detail->PackUint(42);
  EXPECT_TRUE(
      absl::IsInvalidArgument(UnpackStatus(bad_detail->bytes()).status()));
}

TEST(MsgpackWriterEncodingTest, WireSizeHelpersMatchEncodedSizes) {
  {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok());
    writer->PackNil();
    EXPECT_EQ(MsgpackWriter::NilSize(), writer->bytes().size());
  }
  for (const bool value : {false, true}) {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok());
    writer->PackBool(value);
    EXPECT_EQ(MsgpackWriter::BoolSize(), writer->bytes().size());
  }
  for (const std::uint64_t value :
       {std::uint64_t{0}, std::uint64_t{1}, std::uint64_t{127},
        std::uint64_t{128}, std::uint64_t{255}, std::uint64_t{256},
        std::uint64_t{65535}, std::uint64_t{65536}, std::uint64_t{4294967295},
        std::uint64_t{4294967296}, std::numeric_limits<std::uint64_t>::max()}) {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok());
    writer->PackUint(value);
    EXPECT_EQ(MsgpackWriter::UintSize(value), writer->bytes().size())
        << "value " << value;
  }
  for (const std::int64_t value :
       {std::int64_t{0}, std::int64_t{1}, std::int64_t{127}, std::int64_t{128},
        std::int64_t{-1}, std::int64_t{-32}, std::int64_t{-33},
        std::int64_t{-128}, std::int64_t{-129}, std::int64_t{-32768},
        std::int64_t{-32769}, std::int64_t{-2147483648LL},
        std::int64_t{-2147483649LL}, std::numeric_limits<std::int64_t>::min(),
        std::numeric_limits<std::int64_t>::max()}) {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok());
    writer->PackInt(value);
    EXPECT_EQ(MsgpackWriter::IntSize(value), writer->bytes().size())
        << "value " << value;
  }
  for (const size_t length :
       {size_t{0}, size_t{1}, size_t{31}, size_t{32}, size_t{255}, size_t{256},
        size_t{65535}, size_t{65536}}) {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok());
    ASSERT_TRUE(writer->PackString(std::string(length, 's')).ok());
    EXPECT_EQ(MsgpackWriter::StringSize(length), writer->bytes().size())
        << "length " << length;
    EXPECT_EQ(MsgpackWriter::StringHeaderSize(length) + length,
              writer->bytes().size())
        << "length " << length;
  }
  for (const size_t length : {size_t{0}, size_t{1}, size_t{255}, size_t{256},
                              size_t{65535}, size_t{65536}}) {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok());
    ASSERT_TRUE(writer->PackBinary(std::string(length, 'b')).ok());
    EXPECT_EQ(MsgpackWriter::BinarySize(length), writer->bytes().size())
        << "length " << length;
    EXPECT_EQ(MsgpackWriter::BinaryHeaderSize(length) + length,
              writer->bytes().size())
        << "length " << length;

    auto header_writer = MsgpackWriter::Create();
    ASSERT_TRUE(header_writer.ok());
    ASSERT_TRUE(header_writer->PackBinaryHeader(length).ok());
    EXPECT_EQ(header_writer->bytes().size(),
              MsgpackWriter::BinaryHeaderSize(length))
        << "length " << length;
    EXPECT_EQ(header_writer->bytes(),
              writer->bytes().substr(0, header_writer->bytes().size()))
        << "length " << length;
  }
  for (const size_t count : {size_t{0}, size_t{1}, size_t{15}, size_t{16},
                             size_t{65535}, size_t{65536}}) {
    auto array_writer = MsgpackWriter::Create();
    ASSERT_TRUE(array_writer.ok());
    ASSERT_TRUE(array_writer->PackArrayHeader(count).ok());
    EXPECT_EQ(MsgpackWriter::ArrayHeaderSize(count),
              array_writer->bytes().size())
        << "count " << count;

    auto map_writer = MsgpackWriter::Create();
    ASSERT_TRUE(map_writer.ok());
    ASSERT_TRUE(map_writer->PackMapHeader(count).ok());
    EXPECT_EQ(MsgpackWriter::MapHeaderSize(count), map_writer->bytes().size())
        << "count " << count;
  }
}

TEST(MsgpackWriterEncodingTest,
     PackRecordWithSizeMatchesPackRecordAndRollsBack) {
  for (const size_t payload_size :
       {size_t{0}, size_t{1}, size_t{253}, size_t{254}, size_t{65532},
        size_t{65533}, size_t{65540}}) {
    const std::string payload(payload_size, 'p');
    const size_t record_size = MsgpackWriter::BinarySize(payload.size());

    auto via_record = MsgpackWriter::Create();
    ASSERT_TRUE(via_record.ok());
    ASSERT_TRUE(via_record
                    ->PackRecord([&payload](MsgpackWriter* child) {
                      return child->PackBinary(payload);
                    })
                    .ok());

    auto via_sized = MsgpackWriter::Create();
    ASSERT_TRUE(via_sized.ok());
    ASSERT_TRUE(via_sized->Reserve(MsgpackWriter::BinarySize(record_size)));
    const size_t reserved_capacity = via_sized->bytes().capacity();
    ASSERT_TRUE(via_sized
                    ->PackRecordWithSize(record_size,
                                         [&payload](MsgpackWriter* child) {
                                           return child->PackBinary(payload);
                                         })
                    .ok());
    EXPECT_EQ(via_sized->bytes(), via_record->bytes())
        << "payload_size " << payload_size;
    EXPECT_EQ(via_sized->bytes().capacity(), reserved_capacity)
        << "payload_size " << payload_size;
  }

  // Child failure rolls back both the binary header and any partial child bytes.
  {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok());
    writer->PackUint(7);
    const std::string before = writer->bytes();
    const absl::Status status =
        writer->PackRecordWithSize(10, [](MsgpackWriter* child) {
          child->PackUint(1);
          return absl::InvalidArgumentError("child failed");
        });
    EXPECT_TRUE(absl::IsInvalidArgument(status)) << status;
    EXPECT_EQ(writer->bytes(), before);
  }

  // Size mismatch rolls back cleanly and reports InternalError.
  {
    auto writer = MsgpackWriter::Create();
    ASSERT_TRUE(writer.ok());
    writer->PackUint(7);
    const std::string before = writer->bytes();
    const absl::Status status =
        writer->PackRecordWithSize(10, [](MsgpackWriter* child) {
          child->PackUint(1);
          return absl::OkStatus();
        });
    EXPECT_TRUE(absl::IsInternal(status)) << status;
    EXPECT_EQ(writer->bytes(), before);
  }
}

TEST(IoBytesLittleEndianTest, RoundTripsAndMatchesExplicitByteOrder) {
  std::string buffer;
  buffer.push_back('!');  // Unaligned prefix.
  io::AppendLittleEndian<std::uint16_t>(buffer, 0x1234U);
  io::AppendLittleEndian<std::uint32_t>(buffer, 0x12345678U);
  io::AppendLittleEndian<std::uint64_t>(buffer, 0x0123456789abcdefULL);
  buffer.push_back('?');  // Extra trailing byte.

  EXPECT_EQ(buffer.substr(1, 2), std::string("\x34\x12", 2));
  EXPECT_EQ(buffer.substr(3, 4), std::string("\x78\x56\x34\x12", 4));
  EXPECT_EQ(buffer.substr(7, 8),
            std::string("\xef\xcd\xab\x89\x67\x45\x23\x01", 8));

  const std::string_view view(buffer);
  EXPECT_EQ(io::LoadLittleEndian<std::uint16_t>(view.substr(1)), 0x1234U);
  EXPECT_EQ(io::LoadLittleEndian<std::uint32_t>(view.substr(3)), 0x12345678U);
  EXPECT_EQ(io::LoadLittleEndian<std::uint64_t>(view.substr(7)),
            0x0123456789abcdefULL);
}

}  // namespace
}  // namespace a11::data
