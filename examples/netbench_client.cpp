// Measures round-trip times to a netbench_server over TCP or UDP. Run it without arguments for its usage.

#include "netbench/command_line.hpp"
#include "netbench/message.hpp"
#include "netbench/statistics.hpp"

#include "pzynet/core/clock.hpp"
#include "pzynet/socket/poller.hpp"
#include "pzynet/socket/resolver.hpp"
#include "pzynet/socket/tcp.hpp"
#include "pzynet/socket/udp_socket.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using namespace pzynet;
using std::chrono::milliseconds;

constexpr const char* usage =
    "usage: netbench_client ping <host> tcp|udp [options]\n"
    "       netbench_client bench <host> [tcp|udp] [options]      (both without a protocol)\n"
    "\n"
    "  --port <port>        port of the server (default 7777)\n"
    "  --timeout <ms>       UDP: a round trip without an echo for this long is lost (default 1000)\n"
    "  --count <n>          round trips; bench: per run, protocol and size (default ping 10, bench 100)\n"
    "ping only:\n"
    "  --size <bytes>       payload size (default 64)\n"
    "  --interval <ms>      time between round trips (default 1000)\n"
    "bench only:\n"
    "  --sizes <n,n,...>    payload sizes; those above 65507 are tested over TCP only\n"
    "  --runs <n>           runs over all protocols and sizes (default 5)\n"
    "  --csv <file>         also write the statistics of every run to a file\n";

constexpr milliseconds tcp_timeout(5000);
constexpr std::size_t probe_size = 64;
constexpr int max_probes = 3;
constexpr int warm_up_round_trips = 10;
constexpr int max_consecutive_losses = 10;
constexpr std::size_t max_unfragmented_udp = 1472; // 1500-byte MTU minus the IPv4 and UDP headers

enum class Protocol
{
    tcp,
    udp,
};

const char* to_string(Protocol protocol)
{
    return protocol == Protocol::tcp ? "tcp" : "udp";
}

bool is_fragmented(Protocol protocol, std::size_t size)
{
    return protocol == Protocol::udp && size > max_unfragmented_udp;
}

// --- Command line --------------------------------------------------------------------------------------

struct UsageError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct Options
{
    bool bench = false;
    std::string host;
    std::vector<Protocol> protocols;
    std::uint16_t port = netbench::default_port;
    milliseconds timeout{1000};
    std::uint32_t count = 0;
    std::size_t size = 64;
    milliseconds interval{1000};
    std::vector<std::size_t> sizes{64, 256, 1024, 1472, 4096, 16384, 65507, 262144, 1048576};
    std::uint32_t runs = 5;
    std::string csv;
};

std::size_t parse_size(std::string_view text, std::size_t max)
{
    constexpr auto min = static_cast<std::uint32_t>(netbench::min_payload_size);
    return netbench::parse_number("payload size", text, min, static_cast<std::uint32_t>(max));
}

std::vector<std::size_t> parse_sizes(std::string_view text, std::size_t max)
{
    std::vector<std::size_t> sizes;
    for (;;)
    {
        const std::size_t comma = text.find(',');
        sizes.push_back(parse_size(text.substr(0, comma), max));
        if (comma == std::string_view::npos)
            return sizes;
        text.remove_prefix(comma + 1);
    }
}

Options parse_options(const std::vector<std::string>& args)
{
    if (args.size() < 2 || (args[0] != "ping" && args[0] != "bench"))
        throw UsageError("expected 'ping <host>' or 'bench <host>'");

    Options options;
    options.bench = args[0] == "bench";
    options.host = args[1];
    options.count = options.bench ? 100 : 10;

    std::size_t next = 2;
    if (next < args.size() && (args[next] == "tcp" || args[next] == "udp"))
        options.protocols = {args[next++] == "tcp" ? Protocol::tcp : Protocol::udp};
    else if (options.bench)
        options.protocols = {Protocol::tcp, Protocol::udp};
    else
        throw UsageError("ping needs a protocol: tcp or udp");

    const bool only_udp = options.protocols == std::vector<Protocol>{Protocol::udp};
    const std::size_t max_size = only_udp ? netbench::max_udp_payload_size : netbench::max_payload_size;

    while (next < args.size())
    {
        const std::string& name = args[next++];
        const auto value = [&]() -> const std::string& {
            if (next == args.size())
                throw UsageError(name + " needs a value");
            return args[next++];
        };
        if (name == "--port")
            options.port = netbench::parse_port(value());
        else if (name == "--timeout")
            options.timeout = milliseconds(netbench::parse_number(name, value(), 1, 60000));
        else if (name == "--count")
            options.count = netbench::parse_number(name, value(), 1, 1000000);
        else if (name == "--size" && !options.bench)
            options.size = parse_size(value(), max_size);
        else if (name == "--interval" && !options.bench)
            options.interval = milliseconds(netbench::parse_number(name, value(), 0, 3600000));
        else if (name == "--sizes" && options.bench)
            options.sizes = parse_sizes(value(), max_size);
        else if (name == "--runs" && options.bench)
            options.runs = netbench::parse_number(name, value(), 1, 10000);
        else if (name == "--csv" && options.bench)
            options.csv = value();
        else
            throw UsageError("unknown argument for " + args[0] + ": " + name);
    }
    return options;
}

// --- Round trips ---------------------------------------------------------------------------------------

double to_milliseconds(Duration duration)
{
    return std::chrono::duration<double, std::milli>(duration).count();
}

/// Time left until `deadline`, rounded up so that a wait does not end just before it.
milliseconds time_left(TimePoint deadline)
{
    return std::max(milliseconds(0), std::chrono::ceil<milliseconds>(deadline - Clock::now()));
}

/// The server cannot be reached, or stopped answering.
struct ServerError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

/// A way to exchange messages with the server. Another protocol, such as RakNet, would be another Exchange.
class Exchange
{
public:
    virtual ~Exchange() = default;

    /// Sends the complete request `message` and waits for its reply. Returns the time from just before
    /// sending until the last byte of the reply arrived, or nothing if the round trip was lost. Throws if
    /// the server cannot be reached.
    virtual std::optional<Duration> round_trip(ByteView message, std::uint32_t sequence) = 0;
};

class TcpExchange : public Exchange
{
public:
    explicit TcpExchange(const Endpoint& server) : reply_(netbench::max_payload_size)
    {
        stream_.open(IpAddress::Family::v4);
        stream_.set_non_blocking(true);
        stream_.set_no_delay(true);

        const TimePoint start = Clock::now();
        std::error_code ec;
        stream_.connect(server, ec);
        if (ec == std::errc::operation_in_progress)
        {
            poller_.add(stream_, PollEvents::writable);
            wait(start + tcp_timeout, "connecting");
            stream_.finish_connect(ec);
            poller_.modify(stream_, PollEvents::readable);
        }
        else if (!ec)
            poller_.add(stream_, PollEvents::readable);
        connect_time_ = Clock::now() - start;
        if (ec)
            throw ServerError("cannot connect over TCP: " + ec.message());
    }

    Duration connect_time() const { return connect_time_; }

    std::optional<Duration> round_trip(ByteView message, std::uint32_t sequence) override
    {
        const TimePoint start = Clock::now();
        const TimePoint deadline = start + tcp_timeout;
        std::error_code ec;

        for (ByteView rest = message; !rest.empty();)
        {
            const std::size_t sent = stream_.send(rest, ec);
            if (ec == std::errc::operation_would_block)
            {
                poller_.modify(stream_, PollEvents::writable);
                wait(deadline, "a TCP round trip");
                poller_.modify(stream_, PollEvents::readable);
                continue;
            }
            if (ec)
                throw_broken(ec.message());
            rest = rest.subspan(sent);
        }

        for (std::size_t received = 0; received < message.size();)
        {
            const std::size_t size =
                stream_.receive(MutableByteView(reply_.data() + received, message.size() - received), ec);
            if (ec == std::errc::operation_would_block)
            {
                wait(deadline, "a TCP round trip");
                continue;
            }
            if (ec)
                throw_broken(ec.message());
            if (size == 0)
                throw_broken("closed by the server");
            received += size;
        }
        const Duration elapsed = Clock::now() - start;

        const std::optional<netbench::Header> header = netbench::read_header(reply_);
        if (!header || header->type != netbench::MessageType::reply || header->sequence != sequence ||
            header->payload_size != message.size())
            throw_broken("the reply is not from a netbench_server");
        return elapsed;
    }

private:
    [[noreturn]] static void throw_broken(const std::string& why)
    {
        throw ServerError("the TCP connection failed: " + why);
    }

    [[noreturn]] static void throw_timeout(const std::string& what)
    {
        throw ServerError(what + " timed out after " + std::to_string(tcp_timeout.count()) + " ms");
    }

    void wait(TimePoint deadline, const char* what)
    {
        while (poller_.wait(events_, time_left(deadline)) == 0)
        {
            if (Clock::now() >= deadline)
                throw_timeout(what);
        }
    }

    TcpStream stream_;
    Poller poller_;
    std::vector<PollEvent> events_;
    std::vector<std::uint8_t> reply_;
    Duration connect_time_{};
};

class UdpExchange : public Exchange
{
public:
    UdpExchange(const Endpoint& server, milliseconds timeout)
        : server_(server), timeout_(timeout), reply_(65536)
    {
        socket_.open(IpAddress::Family::v4);
        socket_.bind(Endpoint(IpAddress::any_v4(), 0));
        socket_.set_non_blocking(true);
        poller_.add(socket_, PollEvents::readable);
    }

    std::optional<Duration> round_trip(ByteView message, std::uint32_t sequence) override
    {
        const TimePoint start = Clock::now();
        const TimePoint deadline = start + timeout_;
        std::error_code ec;
        socket_.send_to(message, server_, ec);
        if (ec && ec != std::errc::operation_would_block) // would-block: never sent, so it will time out
            throw ServerError("cannot send over UDP: " + ec.message());

        for (;;)
        {
            Endpoint from;
            const std::size_t size = socket_.receive_from(reply_, from, ec);
            const TimePoint now = Clock::now();
            if (now > deadline)
                return std::nullopt;
            if (ec == std::errc::operation_would_block)
            {
                poller_.wait(events_, time_left(deadline));
                continue;
            }
            if (ec)
                throw ServerError("cannot receive over UDP: " + ec.message());

            // The late echo of a round trip already given up has an older sequence number. The sender is not
            // compared: a server with several addresses may reply from another one than it was asked on.
            const auto header = netbench::read_datagram(ByteView(reply_.data(), size));
            if (header && header->type == netbench::MessageType::reply &&
                header->sequence == sequence && size == message.size())
                return now - start;
        }
    }

private:
    Endpoint server_;
    milliseconds timeout_;
    UdpSocket socket_;
    Poller poller_;
    std::vector<PollEvent> events_;
    std::vector<std::uint8_t> reply_;
};

/// Builds the requests of one client, each with its own sequence number and new filler.
class Requests
{
public:
    std::optional<Duration> round_trip(Exchange& exchange, std::size_t size)
    {
        message_.resize(size);
        for (std::size_t i = 0; i < size; i += sizeof(std::uint64_t))
        {
            const std::uint64_t filler = random_();
            std::memcpy(message_.data() + i, &filler, std::min(sizeof filler, size - i));
        }
        const std::uint32_t sequence = ++sequence_;
        netbench::write_header(
            {netbench::MessageType::request, sequence, static_cast<std::uint32_t>(size)}, message_);
        return exchange.round_trip(message_, sequence);
    }

private:
    std::vector<std::uint8_t> message_;
    std::mt19937_64 random_;
    std::uint32_t sequence_ = 0;
};

/// A missing UDP server is only visible as silence, so ask for a sign of life before measuring.
void probe(Exchange& exchange, Requests& requests)
{
    for (int i = 0; i < max_probes; ++i)
    {
        if (requests.round_trip(exchange, probe_size))
            return;
    }
    throw ServerError("no answer over UDP");
}

// --- ping ----------------------------------------------------------------------------------------------

int run_ping(const Options& options, const Endpoint& server)
{
    Requests requests;
    std::unique_ptr<Exchange> exchange;
    if (options.protocols.front() == Protocol::tcp)
    {
        auto tcp = std::make_unique<TcpExchange>(server);
        std::printf("connected to %s over TCP in %.3f ms\n", server.to_string().c_str(),
                    to_milliseconds(tcp->connect_time()));
        exchange = std::move(tcp);
    }
    else
    {
        exchange = std::make_unique<UdpExchange>(server, options.timeout);
        probe(*exchange, requests);
        std::printf("%s answers over UDP\n", server.to_string().c_str());
    }
    std::fflush(stdout);

    std::vector<double> times;
    std::size_t lost = 0;
    for (std::uint32_t i = 1; i <= options.count; ++i)
    {
        const TimePoint start = Clock::now();
        if (const std::optional<Duration> time = requests.round_trip(*exchange, options.size))
        {
            times.push_back(to_milliseconds(*time));
            std::printf("%u: %zu bytes, %.3f ms\n", static_cast<unsigned>(i), options.size, times.back());
        }
        else
        {
            ++lost;
            std::printf("%u: %zu bytes, lost\n", static_cast<unsigned>(i), options.size);
        }
        std::fflush(stdout);
        if (i < options.count)
            std::this_thread::sleep_until(start + options.interval);
    }

    const netbench::Statistics s = netbench::summarize(std::move(times), lost);
    std::printf("\n%zu of %u round trips completed, %.1f %% lost\n", s.count,
                static_cast<unsigned>(options.count), s.loss_percent());
    if (s.count == 0)
        return 1;
    std::printf("min %.3f, median %.3f, mean %.3f, p95 %.3f, max %.3f ms\n", s.min, s.median, s.mean, s.p95,
                s.max);
    return 0;
}

// --- bench ---------------------------------------------------------------------------------------------

/// The results of one protocol and payload size over all runs.
struct Combination
{
    Protocol protocol = Protocol::tcp;
    std::size_t size = 0;
    std::vector<double> times{};
    std::size_t lost = 0;
    std::vector<double> run_medians{};
    bool no_reply = false; ///< too many losses in a row; later runs skip it
};

class CsvFile
{
public:
    explicit CsvFile(const std::string& path) : path_(path), file_(std::fopen(path.c_str(), "w"))
    {
        if (!file_)
            throw std::runtime_error("cannot write to " + path);
        std::fprintf(file_.get(), "protocol,payload_size,fragmented,run,status,completed,lost,loss_percent,"
                                  "min_ms,median_ms,mean_ms,p95_ms,max_ms\n");
        check();
    }

    void write(const Combination& combination, std::uint32_t run, const char* status,
               const netbench::Statistics& s)
    {
        std::fprintf(file_.get(), "%s,%zu,%s,%u,%s,%zu,%zu,", to_string(combination.protocol),
                     combination.size, is_fragmented(combination.protocol, combination.size) ? "yes" : "no",
                     static_cast<unsigned>(run), status, s.count, s.lost);
        if (s.count + s.lost > 0)
            std::fprintf(file_.get(), "%.1f", s.loss_percent());
        if (s.count > 0)
            std::fprintf(file_.get(), ",%.3f,%.3f,%.3f,%.3f,%.3f\n", s.min, s.median, s.mean, s.p95, s.max);
        else
            std::fprintf(file_.get(), ",,,,,\n");
        check();
    }

private:
    struct Close
    {
        void operator()(std::FILE* file) const { std::fclose(file); }
    };

    /// Flushes, so that an interrupted benchmark leaves the finished rows behind.
    void check()
    {
        if (std::fflush(file_.get()) != 0 || std::ferror(file_.get()))
            throw std::runtime_error("cannot write to " + path_);
    }

    std::string path_;
    std::unique_ptr<std::FILE, Close> file_;
};

/// One run of one combination: the warm-up, then the timed round trips. Adds the results to `combination`.
netbench::Statistics measure(Exchange& exchange, Requests& requests, std::uint32_t count,
                             Combination& combination)
{
    std::vector<double> times;
    std::size_t lost = 0;
    int consecutive_losses = 0;
    const auto try_round_trip = [&] {
        const std::optional<Duration> time = requests.round_trip(exchange, combination.size);
        consecutive_losses = time ? 0 : consecutive_losses + 1;
        combination.no_reply = consecutive_losses >= max_consecutive_losses;
        return time;
    };

    for (int i = 0; i < warm_up_round_trips && !combination.no_reply; ++i)
        try_round_trip();
    for (std::uint32_t i = 0; i < count && !combination.no_reply; ++i)
    {
        if (const std::optional<Duration> time = try_round_trip())
            times.push_back(to_milliseconds(*time));
        else
            ++lost;
    }

    combination.times.insert(combination.times.end(), times.begin(), times.end());
    combination.lost += lost;
    const netbench::Statistics statistics = netbench::summarize(std::move(times), lost);
    if (statistics.count > 0)
        combination.run_medians.push_back(statistics.median);
    return statistics;
}

void print_table(const std::vector<Combination>& combinations)
{
    std::printf("\nround-trip times in ms\n");
    std::printf("%-8s %8s %9s %9s %9s %9s %9s %7s %10s %11s\n", "protocol", "size", "min", "median",
                "mean", "p95", "max", "loss %", "low median", "high median");
    for (const Combination& c : combinations)
    {
        std::printf("%-8s %8zu", to_string(c.protocol), c.size);
        const netbench::Statistics s = netbench::summarize(c.times, c.lost);
        if (s.count == 0)
        {
            std::printf(" %9s %9s %9s %9s %9s", "-", "-", "-", "-", "-");
            if (s.lost > 0)
                std::printf(" %7.1f", s.loss_percent());
            else
                std::printf(" %7s", "-"); // given up during the warm-up
            std::printf(" %10s %11s", "-", "-");
        }
        else
        {
            const auto medians = std::minmax_element(c.run_medians.begin(), c.run_medians.end());
            std::printf(" %9.3f %9.3f %9.3f %9.3f %9.3f %7.1f %10.3f %11.3f", s.min, s.median, s.mean,
                        s.p95, s.max, s.loss_percent(), *medians.first, *medians.second);
        }
        if (c.no_reply)
            std::printf("  no reply");
        if (is_fragmented(c.protocol, c.size))
            std::printf("  fragmented");
        std::printf("\n");
    }
}

int run_bench(const Options& options, const Endpoint& server)
{
    std::vector<Combination> combinations;
    bool uses_udp = false;
    for (const Protocol protocol : options.protocols)
    {
        for (const std::size_t size : options.sizes)
        {
            if (protocol == Protocol::udp && size > netbench::max_udp_payload_size)
            {
                std::fprintf(stderr, "%zu bytes: TCP only, too large for UDP\n", size);
                continue;
            }
            combinations.push_back({protocol, size});
            uses_udp = uses_udp || protocol == Protocol::udp;
        }
    }

    Requests requests;
    UdpExchange udp(server, options.timeout);
    if (uses_udp)
        probe(udp, requests);

    std::optional<CsvFile> csv;
    if (!options.csv.empty())
        csv.emplace(options.csv);

    for (std::uint32_t run = 1; run <= options.runs; ++run)
    {
        std::fprintf(stderr, "run %u of %u\n", static_cast<unsigned>(run),
                     static_cast<unsigned>(options.runs));
        for (Combination& combination : combinations)
        {
            netbench::Statistics statistics;
            const char* status = "skipped";
            if (!combination.no_reply)
            {
                if (combination.protocol == Protocol::tcp)
                {
                    TcpExchange tcp(server);
                    statistics = measure(tcp, requests, options.count, combination);
                }
                else
                    statistics = measure(udp, requests, options.count, combination);
                status = combination.no_reply ? "no reply" : "ok";
            }
            if (csv)
                csv->write(combination, run, status, statistics);
        }
    }
    print_table(combinations);
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    Options options;
    try
    {
        options = parse_options(std::vector<std::string>(argv + 1, argv + argc));
    }
    catch (const UsageError& error)
    {
        std::fprintf(stderr, "error: %s\n\n%s", error.what(), usage);
        return 2;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 2;
    }

    try
    {
        const std::vector<Endpoint> addresses = resolve(options.host, options.port, ResolveFamily::v4);
        const Endpoint& server = addresses.front();
        return options.bench ? run_bench(options, server) : run_ping(options, server);
    }
    catch (const ServerError& error)
    {
        std::fprintf(stderr,
                     "error: %s\n"
                     "Is netbench_server running on %s, and does its firewall allow TCP and UDP port %u?\n",
                     error.what(), options.host.c_str(), static_cast<unsigned>(options.port));
        return 1;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 1;
    }
}
