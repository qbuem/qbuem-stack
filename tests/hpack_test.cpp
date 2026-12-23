// HPACK: the examples of RFC 7541 Appendix C, and everything that has to be refused.

#include <gtest/gtest.h>

#include <qbuem/http/hpack.hpp>

#include <string>
#include <string_view>
#include <vector>

using namespace qbuem;

namespace {

std::vector<uint8_t> hex(std::string_view s) {
  std::vector<uint8_t> out;
  const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
  std::string digits;
  for (const char c : s)
    if (c != ' ') digits += c;
  for (size_t i = 0; i + 1 < digits.size(); i += 2)
    out.push_back(static_cast<uint8_t>(digit(digits[i]) * 16 + digit(digits[i + 1])));
  return out;
}

/// "name: value|name: value|", with "!" at the end for an error.
std::string decode(HpackDecoder &d, const std::vector<uint8_t> &block) {
  std::string out;
  std::string_view name;
  std::string_view value;
  d.start(block);
  for (;;) {
    const auto step = d.next(name, value);
    if (step == HpackDecoder::Step::End) return out;
    if (step == HpackDecoder::Step::Error) return out + "!";
    ((out += name) += ": ") += value;
    out += "|";
  }
}
std::string decode_one(std::string_view block, size_t table = 4096) {
  HpackDecoder d(table);
  return decode(d, hex(block));
}

constexpr std::string_view kRequest1 = ":method: GET|:scheme: http|:path: /|:authority: www.example.com|";
constexpr std::string_view kRequest2 =
    ":method: GET|:scheme: http|:path: /|:authority: www.example.com|cache-control: no-cache|";
constexpr std::string_view kRequest3 =
    ":method: GET|:scheme: https|:path: /index.html|:authority: www.example.com|custom-key: custom-value|";
constexpr std::string_view kResponse1 =
    ":status: 302|cache-control: private|date: Mon, 21 Oct 2013 20:13:21 GMT|location: https://www.example.com|";
constexpr std::string_view kResponse2 =
    ":status: 307|cache-control: private|date: Mon, 21 Oct 2013 20:13:21 GMT|location: https://www.example.com|";
constexpr std::string_view kResponse3 =
    ":status: 200|cache-control: private|date: Mon, 21 Oct 2013 20:13:22 GMT|location: https://www.example.com|"
    "content-encoding: gzip|set-cookie: foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; version=1|";

} // namespace

TEST(Hpack, SingleFields) { // C.2
  EXPECT_EQ(decode_one("400a637573746f6d2d6b65790d637573746f6d2d686561646572"), "custom-key: custom-header|");
  EXPECT_EQ(decode_one("040c2f73616d706c652f70617468"), ":path: /sample/path|");
  EXPECT_EQ(decode_one("100870617373776f726406736563726574"), "password: secret|");
  EXPECT_EQ(decode_one("82"), ":method: GET|");
}

TEST(Hpack, RequestsPlainAndHuffman) { // C.3, C.4
  for (const auto &blocks : {std::vector<std::string_view>{"828684410f7777772e6578616d706c652e636f6d",
                                                           "828684be58086e6f2d6361636865",
                                                           "828785bf400a637573746f6d2d6b65790c637573746f6d2d76616c7565"},
                             {"828684418cf1e3c2e5f23a6ba0ab90f4ff", "828684be5886a8eb10649cbf",
                              "828785bf408825a849e95ba97d7f8925a849e95bb8e8b4bf"}}) {
    HpackDecoder d;
    EXPECT_EQ(decode(d, hex(blocks[0])), kRequest1);
    EXPECT_EQ(d.table_size(), 57U);
    EXPECT_EQ(decode(d, hex(blocks[1])), kRequest2);
    EXPECT_EQ(d.table_size(), 110U);
    EXPECT_EQ(decode(d, hex(blocks[2])), kRequest3);
    EXPECT_EQ(d.table_size(), 164U);
  }
}

TEST(Hpack, ResponsesWithEviction) { // C.5, C.6: a table of 256 bytes
  for (const auto &blocks :
       {std::vector<std::string_view>{
            "4803333032580770726976617465611d4d6f6e2c203231204f637420323031332032303a31333a323120474d546e1768747470733a"
            "2f2f7777772e6578616d706c652e636f6d",
            "4803333037c1c0bf",
            "88c1611d4d6f6e2c203231204f637420323031332032303a31333a323220474d54c05a04677a69707738666f6f3d4153444a4b48514b"
            "425a584f5157454f50495541585157454f49553b206d61782d6167653d333630303b2076657273696f6e3d31"},
        {"488264025885aec3771a4b6196d07abe941054d444a8200595040b8166e082a62d1bff6e919d29ad171863c78f0b97c8e9ae82ae43d3",
         "4883640effc1c0bf",
         "88c16196d07abe941054d444a8200595040b8166e084a62d1bffc05a839bd9ab77ad94e7821dd7f2e6c7b335dfdfcd5b3960d5af2708"
         "7f3672c1ab270fb5291f9587316065c003ed4ee5b1063d5007"}}) {
    HpackDecoder d(256);
    EXPECT_EQ(decode(d, hex(blocks[0])), kResponse1);
    EXPECT_EQ(d.table_size(), 222U);
    EXPECT_EQ(decode(d, hex(blocks[1])), kResponse2);
    EXPECT_EQ(d.table_size(), 222U);
    EXPECT_EQ(decode(d, hex(blocks[2])), kResponse3);
    EXPECT_EQ(d.table_size(), 215U);
    EXPECT_EQ(d.table_entries(), 3U);
  }
}

TEST(Hpack, Refused) {
  for (const std::string_view bad : {
           "80",                             // index 0
           "be",                             // an entry that does not exist
           "ff80808080808080",               // an index that does not end
           "7f",                             // cut off within the index
           "400a6375",                       // cut off within the name
           "4001610a62",                     // cut off within the value
           "0081ff",                         // Huffman: 8 bits of filling
           "0081fe",                         //          filling with a zero
           "0084ffffffff",                   //          the code for the end
           "3fe21f",                         // table size 4097
           "823f00",                         // a new table size after a field
       })
    EXPECT_TRUE(decode_one(bad).ends_with('!')) << bad;
  EXPECT_EQ(decode_one("3fe11f82"), ":method: GET|"); // table size 4096
  EXPECT_EQ(decode_one("203f0182"), ":method: GET|"); // two changes
}

TEST(Hpack, TableSizes) {
  HpackDecoder d;
  EXPECT_EQ(decode(d, hex("4001610162 4001630164")), "a: b|c: d|");
  EXPECT_EQ(d.table_entries(), 2U);
  EXPECT_EQ(decode(d, hex("3f03 be")), "c: d|"); // 34 bytes: room for one
  EXPECT_EQ(d.table_entries(), 1U);
  // The name comes from an entry that has to go for the new one.
  EXPECT_EQ(decode(d, hex("7e0165")), "c: e|");
  EXPECT_EQ(decode(d, hex("be")), "c: e|");
  // An entry larger than the table empties it, and is no error.
  EXPECT_EQ(decode(d, hex("400161026262")), "a: bb|");
  EXPECT_EQ(d.table_entries(), 0U);
  EXPECT_EQ(d.table_size(), 0U);
}

TEST(Hpack, ManyEntriesStayRight) {
  HpackDecoder d;
  for (int i = 0; i < 5000; ++i) {
    std::string v = std::to_string(i) + std::string(static_cast<size_t>(i % 90), 'x');
    std::vector<uint8_t> block{0x40, 1, 'n', static_cast<uint8_t>(v.size())};
    block.insert(block.end(), v.begin(), v.end());
    block.push_back(0xbe); // and the same again, from the table
    ASSERT_EQ(decode(d, block), "n: " + v + "|n: " + v + "|");
    ASSERT_LE(d.table_size(), 4096U);
  }
}

TEST(Hpack, EncoderIsUnderstood) {
  std::string out;
  HpackEncoder::no_table(out);
  for (const int s : {200, 204, 206, 304, 400, 404, 500, 101, 418, 599}) HpackEncoder::status(out, s);
  HpackEncoder::field(out, "Content-Type", "text/plain");
  HpackEncoder::field(out, "X-Something", std::string(300, 'v'));
  HpackEncoder::field(out, std::string(200, 'N'), "");
  HpackEncoder::field(out, "Set-Cookie", "a=b", true);
  HpackEncoder::field(out, "www-authenticate", "Basic");
  EXPECT_EQ(decode_one("20"), "");
  HpackDecoder d;
  EXPECT_EQ(decode(d, std::vector<uint8_t>(out.begin(), out.end())),
            ":status: 200|:status: 204|:status: 206|:status: 304|:status: 400|:status: 404|:status: 500|"
            ":status: 101|:status: 418|:status: 599|content-type: text/plain|x-something: " +
                std::string(300, 'v') + "|" + std::string(200, 'n') + ": |set-cookie: a=b|www-authenticate: Basic|");
  EXPECT_EQ(d.table_entries(), 0U);
}
