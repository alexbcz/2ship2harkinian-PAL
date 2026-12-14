#ifndef COOP_STREAM_H
#define COOP_STREAM_H

#ifdef ENABLE_MULTIPLAYER

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

namespace CoopTransport {
struct Endpoint {
    std::string host;
    uint16_t port = 0;
    bool localPlaintext = false;
    bool operator==(const Endpoint&) const = default;
};

using Clock = std::chrono::steady_clock;
using Cancelled = std::function<bool()>;

bool ValidEndpoint(const Endpoint& endpoint);

class Stream {
  public:
    Stream();
    ~Stream();
    bool Open(const Endpoint& endpoint, const Cancelled& cancelled, std::string& error);
    static constexpr int PeerClosed = -1;
    static constexpr int ReadFailed = -2;
    // Positive is application bytes and zero means retry.
    int Read(std::span<uint8_t> data);
    size_t Write(std::span<const uint8_t> data, Clock::time_point deadline, const Cancelled& cancelled);
    void WaitRead(std::chrono::milliseconds timeout);

  private:
    struct State;
    std::unique_ptr<State> state;
};
} // namespace CoopTransport

#endif
#endif
