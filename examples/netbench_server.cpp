// Answers netbench_client, which measures round-trip times between two PCs over TCP and UDP.
//   netbench_server [port]        (default 7777; TCP and UDP, IPv4, all interfaces)
//
// There is no authentication: run it on trusted networks only.

#include "netbench/command_line.hpp"
#include "netbench/message.hpp"

#include "pzynet/socket/poller.hpp"
#include "pzynet/socket/tcp.hpp"
#include "pzynet/socket/udp_socket.hpp"

#include <chrono>
#include <cstdio>
#include <exception>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{

using namespace pzynet;

/// Turns a received request into its reply: the same bytes with another type.
void make_reply(netbench::Header header, MutableByteView message)
{
    header.type = netbench::MessageType::reply;
    netbench::write_header(header, message);
}

/// One TCP connection. It receives a complete request, then sends the complete reply, then starts over.
/// Echoing parts as they arrive could deadlock on large messages: neither side would be reading.
class Client
{
public:
    Client(TcpStream stream, std::string name) : stream_(std::move(stream)), name_(std::move(name)) {}

    TcpStream& stream() { return stream_; }
    const std::string& name() const { return name_; }

    /// Whether the client waits to send, rather than to receive.
    bool sending() const { return sending_; }

    /// Continues until the socket would block or one round trip is complete. Returns why the connection has
    /// to be closed, or nullptr to keep it.
    const char* advance()
    {
        std::error_code ec;
        while (!sending_)
        {
            const MutableByteView rest = MutableByteView(buffer_).subspan(done_, expected_ - done_);
            const std::size_t size = stream_.receive(rest, ec);
            if (ec == std::errc::operation_would_block)
                return nullptr;
            if (ec)
                return "connection lost";
            if (size == 0)
                return "disconnected";
            done_ += size;
            if (done_ < expected_)
                continue;

            if (!header_)
            {
                header_ = netbench::read_header(buffer_);
                if (!header_ || header_->type != netbench::MessageType::request)
                    return "sent invalid data";
                expected_ = header_->payload_size;
                if (buffer_.size() < expected_)
                    buffer_.resize(expected_);
            }
            if (done_ == expected_)
            {
                make_reply(*header_, buffer_);
                sending_ = true;
                done_ = 0;
            }
        }

        while (done_ < expected_)
        {
            const std::size_t size = stream_.send(ByteView(buffer_).subspan(done_, expected_ - done_), ec);
            if (ec == std::errc::operation_would_block)
                return nullptr;
            if (ec)
                return "connection lost";
            done_ += size;
        }
        sending_ = false;
        header_.reset();
        expected_ = netbench::header_size;
        done_ = 0;
        return nullptr;
    }

private:
    TcpStream stream_;
    std::string name_;
    std::vector<std::uint8_t> buffer_ = std::vector<std::uint8_t>(netbench::header_size);
    std::optional<netbench::Header> header_; // of the request, once it has been received
    std::size_t expected_ = netbench::header_size;
    std::size_t done_ = 0; // bytes of expected_ received or sent so far
    bool sending_ = false;
};

class Server
{
public:
    explicit Server(std::uint16_t port)
    {
        const Endpoint local(IpAddress::any_v4(), port);
        listener_.listen(local);
        listener_.set_non_blocking(true);
        udp_.bind(local);
        udp_.set_non_blocking(true);
        std::error_code ignored; // the default buffer also works, but holds fewer large datagrams
        udp_.set_receive_buffer_size(netbench::max_payload_size, ignored);
        poller_.add(listener_, PollEvents::readable);
        poller_.add(udp_, PollEvents::readable);
    }

    void run()
    {
        std::vector<PollEvent> events;
        for (;;)
        {
            poller_.wait(events, std::chrono::milliseconds(-1));
            for (const PollEvent& event : events)
            {
                if (event.socket == listener_.native_handle())
                    accept_client();
                else if (event.socket == udp_.native_handle())
                    answer_datagram();
                else
                    serve(event.socket);
            }
        }
    }

private:
    void accept_client()
    {
        Endpoint peer;
        std::error_code ec;
        TcpStream stream = listener_.accept(peer, ec);
        if (ec)
            return; // would-block, or the client already went away
        stream.set_non_blocking(true, ec);
        if (!ec)
            stream.set_no_delay(true, ec);
        if (!ec)
            poller_.add(stream, PollEvents::readable, ec);
        if (ec)
            return;
        const NativeSocket handle = stream.native_handle();
        const auto added = clients_.emplace(handle, Client(std::move(stream), peer.to_string()));
        log(added.first->second, "connected");
    }

    void serve(NativeSocket socket)
    {
        const auto found = clients_.find(socket);
        if (found == clients_.end())
            return;
        Client& client = found->second;

        const bool was_sending = client.sending();
        const char* close_reason = client.advance();
        std::error_code ec;
        if (!close_reason && client.sending() != was_sending)
        {
            const PollEvents interest = client.sending() ? PollEvents::writable : PollEvents::readable;
            poller_.modify(client.stream(), interest, ec);
            if (ec)
                close_reason = "connection lost";
        }
        if (close_reason)
        {
            log(client, close_reason);
            poller_.remove(client.stream(), ec);
            clients_.erase(found);
        }
    }

    /// Answers valid requests and silently ignores everything else. A reply is never larger than its request
    /// and never answered itself, so the server can neither amplify traffic nor loop with another server.
    void answer_datagram()
    {
        Endpoint from;
        std::error_code ec;
        const std::size_t size = udp_.receive_from(datagram_, from, ec);
        if (ec)
            return;
        const MutableByteView message(datagram_.data(), size);
        const std::optional<netbench::Header> header = netbench::read_datagram(message);
        if (!header || header->type != netbench::MessageType::request)
            return;
        make_reply(*header, message);
        udp_.send_to(message, from, ec); // a reply that cannot be sent counts as lost at the client
    }

    static void log(const Client& client, const char* what)
    {
        std::printf("%s %s\n", client.name().c_str(), what);
        std::fflush(stdout);
    }

    TcpListener listener_;
    UdpSocket udp_;
    Poller poller_;
    std::map<NativeSocket, Client> clients_;
    std::vector<std::uint8_t> datagram_ = std::vector<std::uint8_t>(65536);
};

} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc > 2)
            throw std::invalid_argument("usage: netbench_server [port]");
        const std::uint16_t port = argc > 1 ? netbench::parse_port(argv[1]) : netbench::default_port;
        Server server(port);
        std::printf("answering netbench_client on TCP and UDP port %u\n", static_cast<unsigned>(port));
        std::fflush(stdout);
        server.run();
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 1;
    }
}
