#include "Lobby.h"

#ifdef ENABLE_MULTIPLAYER

#include <nlohmann/json.hpp>

#include <array>
#include <charconv>
#include <string_view>
#include <utility>

namespace CoopLobby {
namespace {
using namespace std::chrono_literals;
using namespace CoopTransport;
using Json = nlohmann::json;

constexpr size_t MaxResponseBytes = 256 * 1024;
constexpr size_t MaxHeaderBytes = 4096;

bool ValidID(std::string_view id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

bool ValidInvite(std::string_view invite) {
    return invite.empty() || (invite.size() == 10 &&
                              invite.find_first_not_of("23456789ABCDEFGHJKLMNPQRSTUVWXYZ") == std::string_view::npos);
}

bool ReadRoom(const Json& json, Room& room) {
    if (!json.is_object() || json.value("protocol", 0) != CoopWire::Version ||
        json.value("game", 0u) != CoopWire::Game) {
        return false;
    }
    room.id = json.value("id", std::string{});
    room.name = json.value("name", std::string{});
    room.players = json.value("players", -1);
    room.capacity = json.value("capacity", -1);
    return ValidID(room.id) && CoopWire::ValidName(room.name) && room.capacity >= 1 && room.capacity <= 128 &&
           room.players >= 0 && room.players <= room.capacity;
}

std::string LobbyError(std::string_view error) {
    if (error == "room_not_found") {
        return "Room or invitation unavailable. Refresh the list or check the code.";
    }
    if (error == "room_full") {
        return "This room is full. Try again when a slot opens.";
    }
    if (error == "server_full" || error == "unavailable") {
        return "Anchor is busy. Try again in a moment.";
    }
    if (error == "rate_limited") {
        return "Too many lobby requests. Wait a moment and retry.";
    }
    if (error == "incompatible") {
        return "This Anchor server uses a different game or protocol version.";
    }
    if (error == "invalid_room") {
        return "Enter a room name of 1–64 UTF-8 bytes.";
    }
    return "Anchor rejected the lobby request. Check that the port serves the V1 lobby.";
}

// The Anchor API sends bounded, Content-Length delimited responses. The client
// sends one request per connection and follows no redirects.
bool ResponseShape(std::string_view headers, int& status, size_t& bodyBytes) {
    if (!headers.starts_with("HTTP/1.1 ") || headers.size() < 12) {
        return false;
    }
    const auto rc = std::from_chars(headers.data() + 9, headers.data() + 12, status);
    if (rc.ec != std::errc{} || rc.ptr != headers.data() + 12) {
        return false;
    }
    bool haveLength = false;
    headers.remove_prefix(headers.find("\r\n") + 2);
    while (!headers.empty()) {
        const auto end = headers.find("\r\n");
        if (end == std::string_view::npos) {
            break;
        }
        const auto line = headers.substr(0, end);
        headers.remove_prefix(end + 2);
        if (line.starts_with("Content-Length: ")) {
            if (haveLength) {
                return false;
            }
            const auto digits = line.substr(16);
            const auto rc = std::from_chars(digits.data(), digits.data() + digits.size(), bodyBytes);
            if (rc.ec != std::errc{} || rc.ptr != digits.data() + digits.size() || bodyBytes > MaxResponseBytes) {
                return false;
            }
            haveLength = true;
        }
    }
    return haveLength;
}

std::optional<Json> Http(const Request& work, const Cancelled& cancelled, std::string& error, int& status) {
    Stream stream;
    if (!stream.Open(work.endpoint, cancelled, error)) {
        return std::nullopt;
    }
    const bool list = work.action == Action::List;
    std::string path = "/v1/rooms";
    Json data = { { "protocol", CoopWire::Version }, { "game", CoopWire::Game } };
    switch (work.action) {
        case Action::List:
            break;
        case Action::Create:
            if (!CoopWire::ValidName(work.value)) {
                error = "Enter a room name of 1–64 UTF-8 bytes.";
                return std::nullopt;
            }
            data["name"] = work.value;
            data["private"] = work.privateRoom;
            break;
        case Action::Join:
        case Action::Rotate:
            if (!ValidID(work.value)) {
                error = "Refresh the room list first.";
                return std::nullopt;
            }
            path += "/" + work.value + (work.action == Action::Join ? "/join" : "/rotate-code");
            break;
        case Action::Invite:
            if (work.value.empty() || work.value.size() > 32) {
                error = "Enter the ten-character invitation code.";
                return std::nullopt;
            }
            path += "/join-by-code";
            data["code"] = work.value;
            break;
    }
    const auto host =
        work.endpoint.host.find(':') == std::string::npos ? work.endpoint.host : "[" + work.endpoint.host + "]";
    const std::string body = list ? "" : data.dump();
    std::string wire = std::string(list ? "GET " : "POST ") + path + " HTTP/1.1\r\nHost: " + host + ":" +
                       std::to_string(work.endpoint.port) + "\r\nConnection: close\r\nAccept: application/json\r\n";
    if (!list) {
        wire += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    }
    if (work.action == Action::Rotate) {
        wire += "Authorization: Bearer " + CoopWire::Hex(work.credential) + "\r\n";
    }
    wire += "\r\n" + body;
    const auto deadline = Clock::now() + 5s;
    if (stream.Write(std::span(reinterpret_cast<const uint8_t*>(wire.data()), wire.size()), deadline, cancelled) !=
        wire.size()) {
        error = "Could not send the Anchor lobby request.";
        return std::nullopt;
    }
    std::array<uint8_t, 4096> bytes;
    std::string received;
    size_t bodyStart = 0;
    size_t bodyBytes = 0;
    while (!cancelled() && Clock::now() < deadline) {
        const auto n = stream.Read(bytes);
        if (n < 0) {
            break;
        }
        if (n == 0) {
            stream.WaitRead(25ms);
            continue;
        }
        received.append(reinterpret_cast<const char*>(bytes.data()), static_cast<size_t>(n));
        if (bodyStart == 0) {
            const size_t end = received.find("\r\n\r\n");
            if (end != std::string::npos && end <= MaxHeaderBytes &&
                ResponseShape(std::string_view(received).substr(0, end + 2), status, bodyBytes)) {
                bodyStart = end + 4;
            } else if (end != std::string::npos || received.size() > MaxHeaderBytes) {
                break;
            }
        }
        if (bodyStart != 0 && received.size() >= bodyStart + bodyBytes) {
            auto result =
                Json::parse(received.data() + bodyStart, received.data() + bodyStart + bodyBytes, nullptr, false);
            if (result.is_object()) {
                return result;
            }
            break;
        }
    }
    error = "Invalid or incomplete Anchor lobby response. Check the lobby port.";
    return std::nullopt;
}

Reply Perform(const Request& request, const Cancelled& cancelled) {
    Reply reply{};
    reply.action = request.action;
    try {
        int status = 0;
        const auto response = Http(request, cancelled, reply.error, status);
        if (!response) {
            return reply;
        }
        if (status != 200) {
            reply.error = LobbyError(response->value("error", std::string{}));
            return reply;
        }
        if (request.action == Action::List) {
            const auto it = response->find("rooms");
            if (it != response->end() && it->is_array() && it->size() <= 256) {
                for (const auto& entry : *it) {
                    Room room;
                    if (ReadRoom(entry, room)) {
                        reply.rooms.push_back(std::move(room));
                    }
                }
                return reply;
            }
        } else if (response->contains("room") && ReadRoom(response->at("room"), reply.room)) {
            reply.invite = response->value("invite", std::string{});
            const bool validGrant = request.action == Action::Rotate
                                        ? !reply.invite.empty()
                                        : CoopWire::ReadHex(response->value("grant", std::string{}), reply.grant);
            if (validGrant && ValidInvite(reply.invite)) {
                return reply;
            }
        }
    } catch (const Json::exception&) {
        // Report only a stable message. Responses can contain secrets.
    }
    reply.error = "Invalid Anchor lobby response. Check the server version.";
    return reply;
}
} // namespace

Browser::~Browser() {
    {
        std::lock_guard lock(mutex);
        stopping = true;
    }
    changed.notify_all();
    if (worker.joinable()) {
        worker.join();
    }
}

void Browser::Submit(Request work) {
    std::lock_guard lock(mutex);
    ++serial;
    request = std::move(work);
    reply.reset();
    pending = true;
    if (!worker.joinable()) {
        worker = std::thread(&Browser::Run, this);
    }
    changed.notify_one();
}

void Browser::Cancel() {
    std::lock_guard lock(mutex);
    ++serial;
    request.reset();
    reply.reset();
    pending = false;
}

bool Browser::Pending() const {
    std::lock_guard lock(mutex);
    return pending;
}

std::optional<Reply> Browser::Take() {
    std::lock_guard lock(mutex);
    if (reply.has_value()) {
        pending = false;
    }
    return std::exchange(reply, std::nullopt);
}

void Browser::Run() {
    for (;;) {
        std::optional<Request> work;
        uint64_t id;
        {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] { return stopping || request.has_value(); });
            if (stopping) {
                return;
            }
            id = serial;
            work = std::exchange(request, std::nullopt);
        }
        auto result = Perform(*work, [&] { return stopping || serial != id; });
        std::lock_guard lock(mutex);
        if (serial == id) {
            reply = std::move(result);
        }
    }
}
} // namespace CoopLobby
#endif
