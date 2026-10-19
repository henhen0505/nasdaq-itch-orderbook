#include "feed/mold_wire.h"

#include <gtest/gtest.h>

#include <cstring>

using namespace mde;
using namespace mde::feed;

TEST(MoldWireTest, HeaderEncodesToHandBuiltBytes) {
    char session[kSessionSize];
    make_session(session, "ABC");
    uint8_t out[kMoldHeaderSize];
    encode_mold_header(out, session, 0x0102030405060708ull, 0x090A);

    const uint8_t expected[kMoldHeaderSize] = {'A', 'B', 'C', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
                                               0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A};
    EXPECT_EQ(0, std::memcmp(out, expected, kMoldHeaderSize));
}

TEST(MoldWireTest, DecodesHandBuiltBytes) {
    const uint8_t in[kMoldHeaderSize] = {'S', 'E', 'S', 'S', 'I', 'O', 'N', '0', '1', ' ',
                                         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0xFF, 0xFE};
    const MoldHeader h = decode_mold_header(in);
    EXPECT_EQ(0, std::memcmp(h.session, "SESSION01 ", kSessionSize));
    EXPECT_EQ(256u, h.sequence);
    EXPECT_EQ(0xFFFEu, h.count);
}

TEST(MoldWireTest, RoundTripExtremes) {
    char session[kSessionSize];
    make_session(session, "0123456789");
    const uint64_t seqs[] = {0, 1, 255, 256, 0x00FF00FF00FF00FFull, 0xFFFFFFFFFFFFFFFFull};
    const uint16_t counts[] = {0, 1, 0x00FF, 0x0100, 0xFFFE, 0xFFFF};
    for (uint64_t s : seqs) {
        for (uint16_t c : counts) {
            uint8_t buf[kMoldHeaderSize];
            encode_mold_header(buf, session, s, c);
            const MoldHeader h = decode_mold_header(buf);
            EXPECT_EQ(s, h.sequence);
            EXPECT_EQ(c, h.count);
            EXPECT_EQ(0, std::memcmp(h.session, session, kSessionSize));
        }
    }
}

TEST(MoldWireTest, RequestPacketHasTheSameLayout) {
    char session[kSessionSize];
    make_session(session, "REQ");
    uint8_t req[kRequestPacketSize];
    encode_request_packet(req, session, 1234567, 99);
    uint8_t hdr[kMoldHeaderSize];
    encode_mold_header(hdr, session, 1234567, 99);
    EXPECT_EQ(0, std::memcmp(req, hdr, kMoldHeaderSize));
    const MoldHeader d = decode_request_packet(req);
    EXPECT_EQ(1234567u, d.sequence);
    EXPECT_EQ(99u, d.count);
}

TEST(MoldWireTest, SessionIsSpacePaddedAndTruncatedToTen) {
    char s[kSessionSize];
    make_session(s, "AB");
    EXPECT_EQ(0, std::memcmp(s, "AB        ", kSessionSize));
    make_session(s, "ABCDEFGHIJKLMNOP");
    EXPECT_EQ(0, std::memcmp(s, "ABCDEFGHIJ", kSessionSize));
}

TEST(MoldWireTest, EncodeBigEndianHelpers) {
    uint8_t b[8];
    encode_be_u16(b, 0xABCD);
    EXPECT_EQ(0xAB, b[0]);
    EXPECT_EQ(0xCD, b[1]);
    encode_be_u64(b, 0x1122334455667788ull);
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(0x11 + 0x11 * i, b[i]);
    }
}

TEST(MoldWireTest, SizeConstants) {
    EXPECT_EQ(20u, kMoldHeaderSize);
    EXPECT_EQ(1452u, kDefaultMaxPayloadBytes);
    EXPECT_EQ(1500u - 28u - 20u, kDefaultMaxPayloadBytes);
}
