#ifndef COOP_LOBBY_H
#define COOP_LOBBY_H

#ifdef ENABLE_MULTIPLAYER

#include "2s2h/Network/Stream.h"
#include "2s2h/Network/Wire.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace CoopLobby {
enum class Action { List, Create, Join, Invite, Rotate };

struct Room {
    std::string id, name;
    int players = 0, capacity = 0;
};

struct Request {
    explicit Request(Action operation) : action(operation) {
    }

    Action action;
    CoopTransport::Endpoint endpoint;
    std::string value;
    bool privateRoom = false;
    CoopWire::Credential credential{};
};

struct Reply {
    Action action;
    std::vector<Room> rooms;
    Room room;
    CoopWire::Credential grant{};
    std::string invite, error;
};

class Browser {
  public:
    ~Browser();
    void Submit(Request request);
    void Cancel();
    bool Pending() const;
    std::optional<Reply> Take();

  private:
    void Run();

    mutable std::mutex mutex;
    std::condition_variable changed;
    std::optional<Request> request;
    std::optional<Reply> reply;
    std::thread worker;
    std::atomic<uint64_t> serial{ 0 };
    std::atomic<bool> stopping{ false };
    bool pending = false;
};
} // namespace CoopLobby

void CoopMenu_EndFrame();
void CoopMenu_CloseBrowser();

#endif
#endif
