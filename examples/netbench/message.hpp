// The message format netbench_server and netbench_client exchange over TCP and UDP.
//
// Every message is `payload_size` bytes long: a 16-byte header of four big-endian 32-bit fields (magic with
// the format version, type, sequence number, payload size), then filler.
#pragma once

#include "pzynet/core/byte_io.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace netbench
{

constexpr std::uint16_t default_port = 7777;

constexpr std::size_t header_size = 16;
constexpr std::size_t min_payload_size = header_size;
constexpr std::size_t max_payload_size = 1024 * 1024;
constexpr std::size_t max_udp_payload_size = 65507; // the largest UDP payload IPv4 can carry

constexpr std::uint32_t magic = 0x4E425401; // "NBT", version 1

enum class MessageType : std::uint32_t
{
    request = 1,
    reply = 2,
};

struct Header
{
    MessageType type = MessageType::request;
    std::uint32_t sequence = 0;
    std::uint32_t payload_size = 0; ///< of the whole message, including this header
};

/// Overwrites the first header_size bytes of `message`, which must be at least that long.
inline void write_header(const Header& header, pzynet::MutableByteView message)
{
    std::vector<std::uint8_t> bytes;
    bytes.reserve(header_size);
    pzynet::ByteWriter out(bytes);
    out.u32_be(magic);
    out.u32_be(static_cast<std::uint32_t>(header.type));
    out.u32_be(header.sequence);
    out.u32_be(header.payload_size);
    std::copy(bytes.begin(), bytes.end(), message.begin());
}

/// Reads the header at the start of `data`; empty if it is incomplete or invalid.
inline std::optional<Header> read_header(pzynet::ByteView data)
{
    pzynet::ByteReader in(data);
    const std::uint32_t found_magic = in.u32_be();
    const std::uint32_t type = in.u32_be();
    const std::uint32_t sequence = in.u32_be();
    const std::uint32_t payload_size = in.u32_be();
    if (!in.ok() || found_magic != magic)
        return std::nullopt;
    if (type != static_cast<std::uint32_t>(MessageType::request) &&
        type != static_cast<std::uint32_t>(MessageType::reply))
        return std::nullopt;
    if (payload_size < min_payload_size || payload_size > max_payload_size)
        return std::nullopt;
    return Header{static_cast<MessageType>(type), sequence, payload_size};
}

/// Like read_header(), and also requires that `datagram` is exactly the one message it announces.
inline std::optional<Header> read_datagram(pzynet::ByteView datagram)
{
    const std::optional<Header> header = read_header(datagram);
    if (header && header->payload_size != datagram.size())
        return std::nullopt;
    return header;
}

} // namespace netbench
