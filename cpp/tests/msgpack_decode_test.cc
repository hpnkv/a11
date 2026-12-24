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

/** @file
 * @brief Compares UnpackMsgpack with nlohmann::json::from_msgpack across
 * MessagePack size classes and representations.
 */

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <absl/status/statusor.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "a11/io/bytes.h"
#include "a11/json_codec.h"

#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace a11 {
namespace {

using Json = nlohmann::json;

std::string ToMsgpack(const Json& value) {
  const std::vector<std::uint8_t> encoded = Json::to_msgpack(value);
  return std::string(reinterpret_cast<const char*>(encoded.data()),
                     encoded.size());
}

Json FromNlohmann(std::string_view bytes) {
  const auto* first = reinterpret_cast<const std::uint8_t*>(bytes.data());
  return Json::from_msgpack(first, first + bytes.size(), /*strict=*/true,
                            /*allow_exceptions=*/false);
}

// Compare value and storage type because JSON equality merges some numeric
// types and same-byte strings and binaries.
void ExpectSameAsNlohmann(std::string_view bytes, std::string_view label) {
  const Json expected = FromNlohmann(bytes);
  ASSERT_FALSE(expected.is_discarded()) << label << ": nlohmann rejected these";
  const absl::StatusOr<Json> actual = UnpackMsgpack(bytes, "a value");
  ASSERT_TRUE(actual.ok()) << label << ": " << actual.status().message();
  EXPECT_EQ(*actual, expected) << label;
  EXPECT_EQ(actual->type_name(), expected.type_name()) << label;
  EXPECT_EQ(actual->is_binary(), expected.is_binary()) << label;
  EXPECT_EQ(actual->is_number_unsigned(), expected.is_number_unsigned())
      << label;
  EXPECT_EQ(actual->is_number_integer(), expected.is_number_integer()) << label;
  EXPECT_EQ(actual->is_number_float(), expected.is_number_float()) << label;
  if (expected.is_binary()) {
    EXPECT_EQ(actual->get_binary().has_subtype(),
              expected.get_binary().has_subtype())
        << label;
    if (expected.get_binary().has_subtype()) {
      EXPECT_EQ(actual->get_binary().subtype(), expected.get_binary().subtype())
          << label;
    }
  }
}

// The same, for a value nlohmann's encoder can produce the bytes for.
void ExpectEncodedMatch(const Json& value, std::string_view label) {
  ExpectSameAsNlohmann(ToMsgpack(value), label);
}

std::string Repeat(size_t length, char character = 'x') {
  return std::string(length, character);
}

TEST(MsgpackDecodeTest, StringsMatchAcrossEverySizeClass) {
  // fixstr up to 31, str8 to 255, str16 to 65535, str32 beyond.
  for (const size_t length :
       {size_t{0}, size_t{1}, size_t{31}, size_t{32}, size_t{255}, size_t{256},
        size_t{65535}, size_t{65536}, size_t{65536 + 1}}) {
    ExpectEncodedMatch(Json(Repeat(length)),
                       "string of " + std::to_string(length));
  }
}

TEST(MsgpackDecodeTest, BinaryMatchesAcrossEverySizeClass) {
  for (const size_t length : {size_t{0}, size_t{1}, size_t{255}, size_t{256},
                              size_t{65535}, size_t{65536}}) {
    const std::string payload = Repeat(length, '\xfe');
    ExpectEncodedMatch(
        Json::binary(std::vector<std::uint8_t>(payload.begin(), payload.end())),
        "binary of " + std::to_string(length));
  }
}

TEST(MsgpackDecodeTest, A64KiBStringAndBinaryDecodeToTheSameValue) {
  // The payload size `data/chunk_codec` measures.
  ExpectEncodedMatch(Json{{"id", "bench"}, {"body", Repeat(65536 - 24)}},
                     "the benchmark's 64 KiB object");
  const std::string payload = Repeat(65536, '\x01');
  ExpectEncodedMatch(
      Json::binary(std::vector<std::uint8_t>(payload.begin(), payload.end())),
      "64 KiB of binary");
}

TEST(MsgpackDecodeTest, UnsignedIntegersMatchAcrossEverySizeClass) {
  const std::vector<std::uint64_t> values = {
      0,
      1,
      127,
      128,
      255,
      256,
      65535,
      65536,
      4294967295,
      4294967296,
      1700000000000000ULL,
      std::numeric_limits<std::uint64_t>::max()};
  for (const std::uint64_t value : values) {
    ExpectEncodedMatch(Json(value), "unsigned " + std::to_string(value));
  }
}

TEST(MsgpackDecodeTest, SignedIntegersMatchAcrossEverySizeClass) {
  const std::vector<std::int64_t> values = {
      -1,
      -32,
      -33,
      -128,
      -129,
      -32768,
      -32769,
      -2147483648LL,
      -2147483649LL,
      std::numeric_limits<std::int64_t>::min()};
  for (const std::int64_t value : values) {
    ExpectEncodedMatch(Json(value), "signed " + std::to_string(value));
  }
}

TEST(MsgpackDecodeTest, FloatsMatchBothWidths) {
  for (const double value :
       {0.0, -0.0, 1.5, -1.5, 3.141592653589793, 1e-300, 1e300}) {
    ExpectEncodedMatch(Json(value), "double " + std::to_string(value));
  }
  // Force float32 independently of the encoder's float-width selection.
  const std::string float32 =
      std::string("\xca", 1) + std::string("\x3f\xc0\x00\x00", 4);
  ExpectSameAsNlohmann(float32, "float32 1.5");
}

TEST(MsgpackDecodeTest, NilAndBooleansMatch) {
  ExpectEncodedMatch(Json(nullptr), "nil");
  ExpectEncodedMatch(Json(true), "true");
  ExpectEncodedMatch(Json(false), "false");
}

TEST(MsgpackDecodeTest, ArraysAndMapsMatchAcrossEverySizeClass) {
  for (const size_t count : {size_t{0}, size_t{1}, size_t{15}, size_t{16},
                             size_t{65535}, size_t{65536}}) {
    Json array = Json::array();
    for (size_t index = 0; index < count; ++index) {
      array.push_back(index % 128);
    }
    ExpectEncodedMatch(array, "array of " + std::to_string(count));
  }
  for (const size_t count :
       {size_t{0}, size_t{1}, size_t{15}, size_t{16}, size_t{1000}}) {
    Json object = Json::object();
    for (size_t index = 0; index < count; ++index) {
      object["k" + std::to_string(index)] = index;
    }
    ExpectEncodedMatch(object, "map of " + std::to_string(count));
  }
}

TEST(MsgpackDecodeTest, NestedContainersMatch) {
  ExpectEncodedMatch(
      Json{{"a", Json::array({1, -1, 1.5, nullptr, true, "s"})},
           {"b", Json{{"c", Json::array({Json{{"d", Json::array()}}})}}},
           {"e", Json::object()}},
      "a nested document");
}

TEST(MsgpackDecodeTest, ExtensionsCarryTheirSubtype) {
  // fixext1, 2, 4, 8, 16 then ext8, ext16, ext32.
  struct Case {
    std::uint8_t marker;
    size_t payload_length;
  };

  const std::vector<Case> fixed = {
      {0xd4, 1}, {0xd5, 2}, {0xd6, 4}, {0xd7, 8}, {0xd8, 16}};
  for (const Case& one : fixed) {
    const std::string bytes = std::string(1, static_cast<char>(one.marker)) +
                              std::string(1, '\x2a') +  // subtype 42
                              Repeat(one.payload_length, '\x07');
    ExpectSameAsNlohmann(bytes,
                         "fixext of " + std::to_string(one.payload_length));
  }

  const std::string ext8 = std::string("\xc7", 1) + std::string(1, '\x03') +
                           std::string(1, '\xff') + Repeat(3, '\x07');
  ExpectSameAsNlohmann(ext8, "ext8 subtype 255");

  std::string ext16 = std::string("\xc8", 1);
  ext16 += std::string("\x01\x00", 2);  // 256 bytes
  ext16 += std::string(1, '\x01');
  ext16 += Repeat(256, '\x09');
  ExpectSameAsNlohmann(ext16, "ext16");

  std::string ext32 = std::string("\xc9", 1);
  ext32 += std::string("\x00\x01\x00\x00", 4);  // 65536 bytes
  ext32 += std::string(1, '\x02');
  ext32 += Repeat(65536, '\x0a');
  ExpectSameAsNlohmann(ext32, "ext32");
}

TEST(MsgpackDecodeTest, ForcedSizeClassesDecodeTheSameWay) {
  // A value encoded in a wider class than it needs is legal MessagePack, and a
  // peer in another language may pick one. str16 for one character, array32 for
  // one element, map16 for one entry, uint64 for zero.
  ExpectSameAsNlohmann(
      std::string("\xda", 1) + std::string("\x00\x01", 2) + "z",
      "str16 holding one byte");
  ExpectSameAsNlohmann(std::string("\xdd", 1) +
                           std::string("\x00\x00\x00\x01", 4) +
                           std::string(1, '\x05'),
                       "array32 holding one element");
  ExpectSameAsNlohmann(std::string("\xde", 1) + std::string("\x00\x01", 2) +
                           std::string("\xa1", 1) + "k" +
                           std::string(1, '\x05'),
                       "map16 holding one entry");
  ExpectSameAsNlohmann(std::string("\xcf", 1) +
                           std::string("\x00\x00\x00\x00\x00\x00\x00\x00", 8),
                       "uint64 holding zero");
  ExpectSameAsNlohmann(std::string("\xd3", 1) +
                           std::string("\x00\x00\x00\x00\x00\x00\x00\x01", 8),
                       "int64 holding one");
}

TEST(MsgpackDecodeTest, ARepeatedKeyKeepsTheLastValue) {
  const std::string bytes = std::string("\x82", 1) +  // fixmap of 2
                            std::string("\xa1", 1) + "k" +
                            std::string(1, '\x01') + std::string("\xa1", 1) +
                            "k" + std::string(1, '\x02');
  ExpectSameAsNlohmann(bytes, "a map with a repeated key");
}

TEST(MsgpackDecodeTest, TruncatedInputIsRejected) {
  const std::string complete = ToMsgpack(Json{{"body", Repeat(300)}});
  for (const size_t length :
       {size_t{0}, size_t{1}, size_t{2}, size_t{5}, complete.size() - 1}) {
    const absl::StatusOr<Json> decoded =
        UnpackMsgpack(std::string_view(complete).substr(0, length), "a value");
    EXPECT_FALSE(decoded.ok()) << "truncated to " << length;
  }
}

TEST(MsgpackDecodeTest, TrailingBytesAreRejected) {
  const std::string one = ToMsgpack(Json(1));
  EXPECT_TRUE(UnpackMsgpack(one, "a value").ok());
  EXPECT_FALSE(UnpackMsgpack(one + one, "a value").ok());
  EXPECT_FALSE(UnpackMsgpack(one + std::string(1, '\x00'), "a value").ok());
}

TEST(MsgpackDecodeTest, UnsupportedAndMistypedMarkersAreRejected) {
  // 0xc1 is never a valid marker.
  EXPECT_FALSE(UnpackMsgpack(std::string("\xc1", 1), "a value").ok());
  // A map key has to be a MessagePack string, which nlohmann also requires.
  const std::string integer_key =
      std::string("\x81", 1) + std::string(1, '\x01') + std::string(1, '\x02');
  EXPECT_TRUE(FromNlohmann(integer_key).is_discarded());
  EXPECT_FALSE(UnpackMsgpack(integer_key, "a value").ok());
}

TEST(MsgpackDecodeTest, NestingPastTheCapIsRejected) {
  // 300 nested one-element arrays, past the 256 the scanner allows.
  const std::string deep = Repeat(300, '\x91') + std::string(1, '\xc0');
  EXPECT_FALSE(UnpackMsgpack(deep, "a value").ok());
  // 200 of them decode.
  const std::string shallow = Repeat(200, '\x91') + std::string(1, '\xc0');
  ExpectSameAsNlohmann(shallow, "200 nested arrays");
}

TEST(MsgpackDecodeTest, TheEncoderRoundTripsThroughTheDecoder) {
  const Json value{{"text", "hello"},
                   {"count", 7},
                   {"negative", -7},
                   {"ratio", 0.25},
                   {"flag", true},
                   {"nothing", nullptr},
                   {"list", Json::array({1, 2, 3})},
                   {"nested", Json{{"deep", Repeat(70000)}}}};
  const absl::StatusOr<std::string> encoded = PackMsgpack(value, "a value");
  ASSERT_TRUE(encoded.ok()) << encoded.status().message();
  EXPECT_EQ(*encoded, ToMsgpack(value));
  const absl::StatusOr<Json> decoded = UnpackMsgpack(*encoded, "a value");
  ASSERT_TRUE(decoded.ok()) << decoded.status().message();
  EXPECT_EQ(*decoded, value);
}

void AppendNetworkBytes(std::string& bytes, std::uint64_t value, size_t width) {
  for (size_t i = width; i != 0; --i) {
    bytes.push_back(static_cast<char>((value >> ((i - 1) * 8)) & 255U));
  }
}

std::string NumericArray(std::uint8_t marker, size_t count) {
  std::string bytes;
  if (count < 16) {
    bytes.push_back(static_cast<char>(0x90U | count));
  } else if (count <= 65535) {
    bytes.push_back(static_cast<char>(0xdc));
    AppendNetworkBytes(bytes, count, 2);
  } else {
    bytes.push_back(static_cast<char>(0xdd));
    AppendNetworkBytes(bytes, count, 4);
  }
  const std::array<std::uint64_t, 6> integers{
      0,
      1,
      127,
      4294967295ULL,
      4294967296ULL,
      std::numeric_limits<std::uint64_t>::max()};
  const std::array<std::uint64_t, 10> doubles{0,
                                              0x8000000000000000ULL,
                                              0x3ff8000000000000ULL,
                                              0xbff8000000000000ULL,
                                              1,
                                              0x0010000000000000ULL,
                                              0x7fefffffffffffffULL,
                                              0x7ff0000000000000ULL,
                                              0xfff0000000000000ULL,
                                              0x7ff8000000001234ULL};
  const std::array<std::uint32_t, 10> floats{
      0,           0x80000000U, 0x3fc00000U, 0xbfc00000U, 1,
      0x00800000U, 0x7f7fffffU, 0x7f800000U, 0xff800000U, 0x7fc01234U};
  for (size_t i = 0; i < count; ++i) {
    bytes.push_back(static_cast<char>(marker));
    if (marker == 0xca) {
      AppendNetworkBytes(bytes, floats[i % floats.size()], 4);
    } else if (marker == 0xcb) {
      AppendNetworkBytes(bytes, doubles[i % doubles.size()], 8);
    } else {
      AppendNetworkBytes(bytes, integers[i % integers.size()],
                         marker == 0xce ? 4 : 8);
    }
  }
  return bytes;
}

void ExpectNumericArrayMatch(std::string_view bytes) {
  const Json expected = FromNlohmann(bytes);
  ASSERT_TRUE(expected.is_array());
  const auto actual = UnpackMsgpack(bytes, "numeric array");
  ASSERT_TRUE(actual.ok()) << actual.status();
  ASSERT_EQ(actual->size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    SCOPED_TRACE(i);
    const auto& left = (*actual)[i];
    const auto& right = expected[i];
    ASSERT_EQ(left.type(), right.type());
    if (right.is_number_float()) {
      EXPECT_EQ(std::bit_cast<std::uint64_t>(left.get<double>()),
                std::bit_cast<std::uint64_t>(right.get<double>()));
    } else {
      EXPECT_EQ(left, right);
    }
  }
}

TEST(MsgpackDecodeTest, NumericArrayBatchesPreserveValuesAndStorageTypes) {
  for (const auto marker :
       std::array<std::uint8_t, 4>{0xce, 0xcf, 0xca, 0xcb}) {
    for (const size_t count :
         {size_t{0}, size_t{1}, size_t{15}, size_t{16}, size_t{17}, size_t{127},
          size_t{128}, size_t{129}, size_t{4096}, size_t{65535},
          size_t{65536}}) {
      SCOPED_TRACE(static_cast<unsigned>(marker));
      SCOPED_TRACE(count);
      ExpectNumericArrayMatch(NumericArray(marker, count));
    }
  }
}

TEST(MsgpackDecodeTest, MixedNumericArrayBatchesUseTheGeneralDecoder) {
  for (const size_t index : {size_t{0}, size_t{8}, size_t{15}}) {
    auto bytes = NumericArray(0xcf, 16);
    bytes[3 + index * 9] = static_cast<char>(0xcb);
    ExpectNumericArrayMatch(bytes);
    bytes[3 + index * 9] = static_cast<char>(0xc1);
    EXPECT_FALSE(UnpackMsgpack(bytes, "numeric array").ok());
  }
  const auto numeric = NumericArray(0xce, 16);
  const auto nested = std::string(1, static_cast<char>(0x93)) +
                      std::string(1, static_cast<char>(0xc0)) + numeric +
                      ToMsgpack(Json{{"after", true}});
  ExpectSameAsNlohmann(nested, "nested numeric array and following values");
  EXPECT_FALSE(UnpackMsgpack(numeric + ToMsgpack(Json(1)), "array").ok());
}

TEST(MsgpackDecodeTest, NumericArrayTruncationAndCountsRemainChecked) {
  for (const auto marker :
       std::array<std::uint8_t, 4>{0xce, 0xcf, 0xca, 0xcb}) {
    const auto bytes = NumericArray(marker, 17);
    for (size_t count = 0; count < bytes.size(); ++count) {
      SCOPED_TRACE(count);
      const auto result = UnpackMsgpack(
          std::string_view(bytes).substr(0, count), "numeric array");
      ASSERT_FALSE(result.ok());
      EXPECT_TRUE(absl::IsInvalidArgument(result.status()));
      EXPECT_NE(result.status().message().find("truncated"),
                std::string_view::npos);
    }
  }
  const std::string oversized("\xdd\xff\xff\xff\xff", 5);
  EXPECT_FALSE(UnpackMsgpack(oversized, "array").ok());
  EXPECT_FALSE(UnpackMsgpack(oversized + NumericArray(0xcf, 16), "array").ok());
}

TEST(MsgpackDecodeTest, NumericBatchesPreserveTheGlobalNestingLimit) {
  const auto numeric = NumericArray(0xcf, 16);
  EXPECT_TRUE(
      UnpackMsgpack(Repeat(255, static_cast<char>(0x91)) + numeric, "array")
          .ok());
  const auto deep =
      UnpackMsgpack(Repeat(256, static_cast<char>(0x91)) + numeric, "array");
  ASSERT_FALSE(deep.ok());
  EXPECT_TRUE(absl::IsResourceExhausted(deep.status()));
  EXPECT_TRUE(
      UnpackMsgpack(
          Repeat(256, static_cast<char>(0x91)) + NumericArray(0xcf, 0), "array")
          .ok());
}

#if defined(__unix__) || defined(__APPLE__)
TEST(MsgpackDecodeTest, NumericBatchesReadExactProtectedPageTails) {
  const long native_page = ::sysconf(_SC_PAGESIZE);
  ASSERT_GT(native_page, 0);
  const auto page = static_cast<size_t>(native_page);
  void* address = ::mmap(nullptr, page * 2, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(address, MAP_FAILED);
  const auto release = [page](void* memory) {
    ::munmap(memory, page * 2);
  };
  const std::unique_ptr<void, decltype(release)> owner(address, release);
  auto* end = static_cast<char*>(address) + page;
  ASSERT_EQ(::mprotect(end, page, PROT_NONE), 0);
  for (const auto marker :
       std::array<std::uint8_t, 4>{0xce, 0xcf, 0xca, 0xcb}) {
    for (const size_t count :
         {size_t{16}, size_t{17}, size_t{128}, size_t{129}}) {
      const auto bytes = NumericArray(marker, count);
      ASSERT_LE(bytes.size(), page);
      char* start = end - bytes.size();
      std::memcpy(start, bytes.data(), bytes.size());
      ExpectNumericArrayMatch({start, bytes.size()});
      ++start;
      std::memcpy(start, bytes.data(), bytes.size() - 1);
      EXPECT_FALSE(UnpackMsgpack({start, bytes.size() - 1}, "array").ok());
    }
  }
}
#endif

template <typename T>
void CheckNetworkByteHelpers() {
  for (const T value : {T{0}, T{1}, std::numeric_limits<T>::max()}) {
    std::string expected;
    AppendNetworkBytes(expected, value, sizeof(T));
    for (size_t offset = 0; offset < 16; ++offset) {
      std::string storage(offset + sizeof(T) + 3, 'z');
      io::StoreBigEndian({storage.data() + offset, sizeof(T) + 3}, value);
      EXPECT_EQ(storage.substr(offset, sizeof(T)), expected);
      EXPECT_EQ(storage.substr(0, offset), Repeat(offset, 'z'));
      EXPECT_EQ(storage.substr(offset + sizeof(T)), "zzz");
      EXPECT_EQ(io::LoadBigEndian<T>(std::string_view(storage).substr(offset)),
                value);
      std::string appended;
      io::AppendBigEndian(appended, value);
      EXPECT_EQ(appended, expected);
    }
  }
}

TEST(MsgpackDecodeTest, NetworkByteHelpersPermitUnalignedExactSpans) {
  CheckNetworkByteHelpers<std::uint8_t>();
  CheckNetworkByteHelpers<std::uint16_t>();
  CheckNetworkByteHelpers<std::uint32_t>();
  CheckNetworkByteHelpers<std::uint64_t>();
}

TEST(MsgpackDecodeTest, BatchedUint64EncodingMatchesTheExistingWireBytes) {
  for (const size_t count :
       {size_t{0}, size_t{1}, size_t{15}, size_t{16}, size_t{17}, size_t{4096},
        size_t{65535}, size_t{65536}}) {
    Json array = Json::array();
    for (size_t i = 0; i < count; ++i) {
      array.emplace_back(i % 2 == 0
                             ? 4294967296ULL
                             : std::numeric_limits<std::uint64_t>::max());
    }
    const auto actual = PackMsgpack(array, "array");
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_EQ(*actual, ToMsgpack(array));
    const auto ordered = nlohmann::ordered_json(array);
    const auto ordered_bytes = PackOrderedMsgpack(ordered, "array");
    ASSERT_TRUE(ordered_bytes.ok()) << ordered_bytes.status();
    EXPECT_EQ(*ordered_bytes, *actual);
  }
}

TEST(MsgpackDecodeTest, BatchedEncodingFallsBackForOtherRepresentations) {
  const Json wide(std::uint64_t{4294967296ULL});
  const std::vector<Json> replacements{Json(std::uint64_t{4294967295ULL}),
                                       Json(std::int64_t{4294967296LL}),
                                       Json(-1),
                                       Json(1.5),
                                       Json(-0.0),
                                       Json(nullptr),
                                       Json(true),
                                       Json("text"),
                                       Json::array({1, 2}),
                                       Json{{"a", 1}},
                                       Json::binary({1, 2, 3})};
  for (const size_t index : {size_t{0}, size_t{8}, size_t{15}}) {
    for (const auto& replacement : replacements) {
      Json array = Json::array();
      array.get_ref<Json::array_t&>().resize(16, wide);
      array[index] = replacement;
      const auto actual = PackMsgpack(array, "array");
      ASSERT_TRUE(actual.ok()) << actual.status();
      EXPECT_EQ(*actual, ToMsgpack(array));
    }
  }
}

}  // namespace
}  // namespace a11
