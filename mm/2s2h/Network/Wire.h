#ifndef COOP_WIRE_H
#define COOP_WIRE_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace CoopWire {
constexpr uint16_t Version = 1;
constexpr uint32_t Game = 0x4d4d504c;
constexpr size_t MaxBody = 512;
constexpr size_t MaxName = 64;
constexpr size_t JointValues = 67;
using Joints = std::array<int16_t, JointValues>;

using Credential = std::array<uint8_t, 32>;

enum class Side { Client, Server };
enum class Kind : uint8_t {
    Hello = 1,
    Welcome,
    Error,
    State,
    Member,
    Leave,
    Room,
    Presence,
    TimeSync,
    TimeRequest,
    ResetRequest,
    ResetStart,
    ResetCommit,
    LateRequest,
    LateInfo,
    Ping,
    Pong
};
enum class Code : uint8_t {
    Malformed = 1,
    Incompatible,
    InvalidAdmission,
    Full,
    RateLimited,
    Unauthorized,
    Unavailable,
    SlowRecipient
};

struct Location {
    int16_t scene = 0;
    int8_t room = 0;
    int32_t entrance = 0;
    bool operator==(const Location&) const = default;
};

struct Position {
    std::array<float, 3> xyz{};
    std::array<int16_t, 3> rotation{};
};

struct Pose {
    uint8_t transformation = 0, mask = 0, rightHand = 0, leftHand = 0;
    int8_t shield = 0;
    uint8_t sheath = 0;
    int8_t heldAction = 0;
    uint8_t heldID = 0;
    int8_t action = 0;
    std::array<uint32_t, 3> flags{};
    float animationValue = 0;
    int16_t animationA = 0, animationB = 0;
    int8_t invincibility = 0;
    Joints joint{}, upper{};
};

// Fields are selected by kind and direction. The field layout lives in Wire.cpp.
struct Message {
    Message() = default;
    explicit Message(Kind messageKind) : kind(messageKind) {
    }

    Kind kind{};
    uint32_t id = 0, target = 0, owner = 0, timeline = 0, generation = 0, revision = 0;
    uint16_t version = Version;
    uint32_t game = Game;
    Credential credential{};
    bool reconnect = false;
    Code code{};
    std::string name;
    bool loaded = false;
    Location location{};
    Position position{};
    Pose pose{};
    uint8_t day = 0;
    uint16_t time = 0;
    int32_t offset = 0;
    int16_t baseSpeed = 0;
    bool syncOnly = false;
    uint16_t countdownMs = 0;
};

struct Frame {
    std::array<uint8_t, MaxBody + 2> data;
    size_t size = 0;
};

uint16_t BodyLength(std::span<const uint8_t, 2> prefix);
bool Decode(std::span<const uint8_t> body, Side side, Message& value);
bool Encode(const Message& value, Side side, Frame& frame);
bool ValidName(std::string_view name);
std::string Hex(const Credential& credential);
bool ReadHex(std::string_view hex, Credential& credential);
const char* ErrorText(Code code);
} // namespace CoopWire

#endif
