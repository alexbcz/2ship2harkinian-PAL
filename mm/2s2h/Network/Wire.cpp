#ifdef ENABLE_MULTIPLAYER

#include "Wire.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <type_traits>

namespace CoopWire {
namespace {
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

bool ValidLocation(const Location& location) {
    return location.scene >= 0 && location.scene < 0x71 && location.room >= -1;
}

bool ValidPosition(const Position& position) {
    return std::ranges::all_of(position.xyz, [](float v) { return std::isfinite(v) && std::abs(v) <= 1'000'000.0f; });
}

bool ValidPose(const Pose& p) {
    return p.transformation < 5 && p.mask < 25 && p.leftHand < 18 && (p.rightHand < 18 || p.rightHand == 255) &&
           p.sheath < 18 && p.shield >= 0 && p.shield < 3 && p.action >= -1 && p.action < 0x53 && p.heldAction >= -1 &&
           p.heldAction < 0x53 && std::isfinite(p.animationValue);
}

bool Valid(const Message& m, Side side) {
    const bool server = side == Side::Server;
    switch (m.kind) {
        case Kind::Hello:
            return !server && m.credential != Credential{};
        case Kind::Welcome:
            return server && m.id != 0 && m.credential != Credential{};
        case Kind::Error:
            return server && m.code >= Code::Malformed && m.code <= Code::SlowRecipient;
        case Kind::State:
        case Kind::Member:
            return ((m.kind == Kind::State && !server) || (m.kind == Kind::Member && server && m.id != 0)) &&
                   ValidName(m.name) && (m.loaded ? ValidLocation(m.location) : m.location == Location{});
        case Kind::Leave:
            return server && m.id != 0;
        case Kind::Room:
            return server && m.generation != 0;
        case Kind::Presence:
            return (!server || m.id != 0) && m.generation && ValidLocation(m.location) && ValidPosition(m.position) &&
                   ValidPose(m.pose);
        case Kind::TimeSync:
        case Kind::TimeRequest:
            return (!server || m.id != 0) && m.generation && m.offset >= -32768 && m.offset <= 32767 &&
                   ((m.kind == Kind::TimeRequest && m.syncOnly) || (m.day >= 1 && m.day <= 3));
        case Kind::ResetRequest:
        case Kind::LateRequest:
            return m.generation && (!server || m.id != 0);
        case Kind::ResetStart:
            return m.generation && (!server || m.countdownMs <= 3000);
        case Kind::ResetCommit:
            return server && m.generation > 1;
        case Kind::LateInfo:
            return m.generation && (server ? m.id != 0 : m.target != 0) && ValidLocation(m.location) &&
                   ValidPosition(m.position);
        case Kind::Ping:
            return !server;
        case Kind::Pong:
            return server;
    }
    return false;
}

class Writer {
  public:
    explicit Writer(std::span<uint8_t> bytes) : rest(bytes) {
    }

    template <class T> void Field(T value) {
        using U = std::make_unsigned_t<T>;
        U bits = std::bit_cast<U>(value);
        for (size_t i = 0; i < sizeof(T); ++i) {
            FieldByte(static_cast<uint8_t>(bits));
            bits >>= 8;
        }
    }

    void Field(float value) {
        Field(std::bit_cast<uint32_t>(value));
    }
    void Field(Kind value) {
        FieldByte(static_cast<uint8_t>(value));
    }
    void Field(Code value) {
        FieldByte(static_cast<uint8_t>(value));
    }
    void Field(bool value) {
        FieldByte(value ? 1 : 0);
    }
    void Text(const std::string& value) {
        FieldByte(static_cast<uint8_t>(value.size()));
        for (unsigned char c : value) {
            FieldByte(c);
        }
    }
    void Bytes(std::span<const uint8_t> value) {
        if (value.size() > rest.size()) {
            good = false;
            return;
        }
        std::ranges::copy(value, rest.begin());
        rest = rest.subspan(value.size());
    }

    std::span<uint8_t> rest;
    bool good = true;

  private:
    void FieldByte(uint8_t value) {
        if (rest.empty()) {
            good = false;
            return;
        }
        rest.front() = value;
        rest = rest.subspan(1);
    }
};

class Reader {
  public:
    explicit Reader(std::span<const uint8_t> bytes) : rest(bytes) {
    }

    template <class T> void Field(T& value) {
        using U = std::make_unsigned_t<T>;
        U bits = 0;
        for (size_t i = 0; i < sizeof(T); ++i) {
            bits |= static_cast<U>(FieldByte()) << (8 * i);
        }
        value = std::bit_cast<T>(bits);
    }

    void Field(float& value) {
        uint32_t bits;
        Field(bits);
        value = std::bit_cast<float>(bits);
    }
    void Field(Kind& value) {
        value = static_cast<Kind>(FieldByte());
    }
    void Field(Code& value) {
        value = static_cast<Code>(FieldByte());
    }
    void Field(bool& value) {
        const auto raw = FieldByte();
        good = good && raw <= 1;
        value = raw == 1;
    }
    void Text(std::string& value) {
        const auto count = FieldByte();
        if (count > MaxName || count > rest.size()) {
            good = false;
            return;
        }
        value.assign(reinterpret_cast<const char*>(rest.data()), count);
        rest = rest.subspan(count);
    }
    void Bytes(std::span<uint8_t> value) {
        if (value.size() > rest.size()) {
            good = false;
            return;
        }
        std::ranges::copy(rest.first(value.size()), value.begin());
        rest = rest.subspan(value.size());
    }

    std::span<const uint8_t> rest;
    bool good = true;

  private:
    uint8_t FieldByte() {
        if (rest.empty()) {
            good = false;
            return 0;
        }
        const auto value = rest.front();
        rest = rest.subspan(1);
        return value;
    }
};

template <typename IO, typename M> void Fields(IO& io, M& m, Side side) {
    const bool server = side == Side::Server;
    const auto sender = [&] {
        if (server) {
            io.Field(m.id);
        }
    };
    const auto location = [&] {
        io.Field(m.location.scene);
        io.Field(m.location.room);
        io.Field(m.location.entrance);
    };
    const auto position = [&] {
        for (auto& value : m.position.xyz) {
            io.Field(value);
        }
        for (auto& value : m.position.rotation) {
            io.Field(value);
        }
    };
    io.Field(m.kind);
    switch (m.kind) {
        case Kind::Hello:
            io.Field(m.version);
            io.Field(m.game);
            io.Field(m.reconnect);
            io.Bytes(m.credential);
            break;
        case Kind::Welcome:
            io.Field(m.id);
            io.Bytes(m.credential);
            break;
        case Kind::Error:
            io.Field(m.code);
            break;
        case Kind::State:
        case Kind::Member:
            sender();
            io.Field(m.revision);
            io.Field(m.loaded);
            location();
            io.Text(m.name);
            break;
        case Kind::Leave:
            io.Field(m.id);
            break;
        case Kind::Room:
            io.Field(m.owner);
            io.Field(m.timeline);
            io.Field(m.generation);
            break;
        case Kind::Presence:
            sender();
            io.Field(m.generation);
            location();
            position();
            io.Field(m.pose.transformation);
            io.Field(m.pose.mask);
            io.Field(m.pose.rightHand);
            io.Field(m.pose.leftHand);
            io.Field(m.pose.shield);
            io.Field(m.pose.sheath);
            io.Field(m.pose.heldAction);
            io.Field(m.pose.heldID);
            io.Field(m.pose.action);
            for (auto& flags : m.pose.flags) {
                io.Field(flags);
            }
            io.Field(m.pose.animationValue);
            io.Field(m.pose.animationA);
            io.Field(m.pose.animationB);
            io.Field(m.pose.invincibility);
            for (auto& value : m.pose.joint) {
                io.Field(value);
            }
            for (auto& value : m.pose.upper) {
                io.Field(value);
            }
            break;
        case Kind::TimeSync:
        case Kind::TimeRequest:
            sender();
            io.Field(m.generation);
            io.Field(m.day);
            io.Field(m.time);
            io.Field(m.offset);
            if (m.kind == Kind::TimeSync) {
                io.Field(m.baseSpeed);
            } else {
                io.Field(m.syncOnly);
            }
            break;
        case Kind::ResetRequest:
        case Kind::LateRequest:
            sender();
            io.Field(m.generation);
            break;
        case Kind::ResetStart:
            io.Field(m.generation);
            if (server) {
                io.Field(m.countdownMs);
            }
            break;
        case Kind::ResetCommit:
            io.Field(m.generation);
            break;
        case Kind::LateInfo:
            io.Field(server ? m.id : m.target);
            io.Field(m.generation);
            location();
            position();
            break;
        case Kind::Ping:
        case Kind::Pong:
            break;
    }
}

int HexDigit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}
} // namespace

bool ValidName(std::string_view name) {
    if (name.empty() || name.size() > MaxName) {
        return false;
    }
    size_t i = 0;
    while (i < name.size()) {
        const auto lead = static_cast<uint8_t>(name[i++]);
        uint32_t code = lead;
        if (lead >= 128) {
            if (lead < 0xC2 || lead > 0xF4) {
                return false;
            }
            const unsigned length = lead < 0xE0 ? 2 : (lead < 0xF0 ? 3 : 4);
            code &= 0x7Fu >> length;
            for (unsigned j = 1; j < length; ++j) {
                if (i == name.size()) {
                    return false;
                }
                const auto next = static_cast<uint8_t>(name[i++]);
                if ((next & 0xC0) != 0x80) {
                    return false;
                }
                code = (code << 6) | (next & 0x3F);
            }
            const uint32_t minimum[] = { 0, 0, 0x80, 0x800, 0x10000 };
            if (code < minimum[length] || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) {
                return false;
            }
        }
        if (code < 32 || (code >= 127 && code <= 159)) {
            return false;
        }
    }
    return true;
}

uint16_t BodyLength(std::span<const uint8_t, 2> prefix) {
    return static_cast<uint16_t>(prefix[0] | (prefix[1] << 8));
}

bool Decode(std::span<const uint8_t> body, Side side, Message& value) {
    if (body.empty() || body.size() > MaxBody) {
        return false;
    }
    value = {};
    Reader reader(body);
    Fields(reader, value, side);
    return reader.good && reader.rest.empty() && Valid(value, side);
}

bool Encode(const Message& value, Side side, Frame& frame) {
    frame.size = 0;
    if (!Valid(value, side)) {
        return false;
    }
    Writer writer(std::span(frame.data).subspan(2));
    Fields(writer, value, side);
    if (!writer.good) {
        return false;
    }
    frame.size = frame.data.size() - writer.rest.size();
    const auto body = frame.size - 2;
    frame.data[0] = static_cast<uint8_t>(body);
    frame.data[1] = static_cast<uint8_t>(body >> 8);
    return true;
}

std::string Hex(const Credential& credential) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out;
    out.reserve(credential.size() * 2);
    for (auto b : credential) {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 15]);
    }
    return out;
}

bool ReadHex(std::string_view hex, Credential& credential) {
    if (hex.size() != credential.size() * 2) {
        return false;
    }
    for (size_t i = 0; i < credential.size(); ++i) {
        const int hi = HexDigit(hex[2 * i]);
        const int lo = HexDigit(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        credential[i] = static_cast<uint8_t>(hi * 16 + lo);
    }
    return credential != Credential{};
}

const char* ErrorText(Code code) {
    switch (code) {
        case Code::Malformed:
            return "Invalid multiplayer data. Check your client and server builds.";
        case Code::Incompatible:
            return "This server uses an incompatible multiplayer protocol.";
        case Code::InvalidAdmission:
            return "Your join or reconnect session expired. Join the room again.";
        case Code::Full:
            return "The room is full. Try again when a slot opens.";
        case Code::RateLimited:
            return "Too many multiplayer messages. Try again in a moment.";
        case Code::Unauthorized:
            return "The server rejected a multiplayer action.";
        case Code::Unavailable:
            return "The multiplayer server is temporarily unavailable.";
        case Code::SlowRecipient:
            return "The connection could not keep up with room traffic.";
    }
    return "Multiplayer connection failed.";
}
} // namespace CoopWire

#endif
