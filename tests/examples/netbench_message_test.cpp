#include "netbench/message.hpp"

#include <catch2/catch_test_macros.hpp>

#include <vector>

using namespace pzynet;
using Bytes = std::vector<std::uint8_t>;

namespace
{

// A request with sequence number 0x01020304 and payload size 64, byte by byte.
const Bytes request_header{'N', 'B', 'T', 1, 0, 0, 0, 1, 1, 2, 3, 4, 0, 0, 0, 64};

Bytes with_byte(Bytes bytes, std::size_t index, std::uint8_t value)
{
    bytes[index] = value;
    return bytes;
}

Bytes with_payload_size(std::uint32_t size)
{
    Bytes bytes = request_header;
    bytes[12] = static_cast<std::uint8_t>(size >> 24);
    bytes[13] = static_cast<std::uint8_t>(size >> 16);
    bytes[14] = static_cast<std::uint8_t>(size >> 8);
    bytes[15] = static_cast<std::uint8_t>(size);
    return bytes;
}

} // namespace

TEST_CASE("netbench header is written into the first 16 bytes of a message", "[examples][netbench]")
{
    Bytes message(20, 0xEE);
    netbench::write_header({netbench::MessageType::request, 0x01020304, 64}, message);

    Bytes expected = request_header;
    expected.resize(20, 0xEE); // the filler is left alone
    CHECK(message == expected);
}

TEST_CASE("netbench header is read back", "[examples][netbench]")
{
    const auto request = netbench::read_header(request_header);
    REQUIRE(request);
    CHECK(request->type == netbench::MessageType::request);
    CHECK(request->sequence == 0x01020304);
    CHECK(request->payload_size == 64);

    const auto reply = netbench::read_header(with_byte(request_header, 7, 2));
    REQUIRE(reply);
    CHECK(reply->type == netbench::MessageType::reply);
}

TEST_CASE("netbench rejects invalid headers", "[examples][netbench]")
{
    CHECK_FALSE(netbench::read_header(Bytes{}));
    CHECK_FALSE(netbench::read_header(Bytes(request_header.begin(), request_header.end() - 1)));
    CHECK_FALSE(netbench::read_header(with_byte(request_header, 0, 'X'))); // magic
    CHECK_FALSE(netbench::read_header(with_byte(request_header, 3, 2)));   // version
    CHECK_FALSE(netbench::read_header(with_byte(request_header, 7, 0)));   // type
    CHECK_FALSE(netbench::read_header(with_byte(request_header, 7, 3)));
    CHECK_FALSE(netbench::read_header(with_byte(request_header, 4, 1)));
}

TEST_CASE("netbench limits the payload size to 16 bytes up to 1 MiB", "[examples][netbench]")
{
    CHECK_FALSE(netbench::read_header(with_payload_size(0)));
    CHECK_FALSE(netbench::read_header(with_payload_size(15)));
    CHECK(netbench::read_header(with_payload_size(16)));
    CHECK(netbench::read_header(with_payload_size(1048576)));
    CHECK_FALSE(netbench::read_header(with_payload_size(1048577)));
    CHECK_FALSE(netbench::read_header(with_payload_size(0xFFFFFFFF)));
}

TEST_CASE("netbench accepts a datagram only if it is exactly one message", "[examples][netbench]")
{
    Bytes datagram = request_header;
    CHECK_FALSE(netbench::read_datagram(datagram)); // claims 64 bytes, has 16: would amplify
    datagram.resize(64);
    CHECK(netbench::read_datagram(datagram));
    datagram.resize(65);
    CHECK_FALSE(netbench::read_datagram(datagram));
}
