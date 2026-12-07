#include "Network.h"

#ifdef ENABLE_MULTIPLAYER

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstring>

namespace {
constexpr size_t MAX_PACKET_BYTES = 1024 * 1024;
constexpr int SOCKET_POLL_MS = 25;
}

bool Network::Enable(const char* host, uint16_t port) {
    if (isEnabled) {
        return true;
    }

    if (SDLNet_Init() == -1) {
        SPDLOG_ERROR("[Multiplayer] SDLNet_Init failed: {}", SDLNet_GetError());
        return false;
    }

    if (SDLNet_ResolveHost(&networkAddress, host, port) == -1) {
        SPDLOG_ERROR("[Multiplayer] Could not resolve relay {}:{}: {}", host, port, SDLNet_GetError());
        SDLNet_Quit();
        return false;
    }

    if (receiveThread.joinable()) {
        receiveThread.join();
    }

    isEnabled = true;
    receiveThread = std::thread(&Network::ReceiveFromServer, this);
    return true;
}

void Network::Disable() {
    if (!isEnabled.exchange(false)) {
        return;
    }

    if (receiveThread.joinable()) {
        receiveThread.join();
    }
    isConnected = false;
    SDLNet_Quit();

    std::lock_guard<std::mutex> lock(outgoingPacketQueueMutex);
    outgoingPacketQueue = {};
}

void Network::OnConnected() {}
void Network::OnDisconnected() {}

void Network::SwapIncomingPacketQueue(std::queue<nlohmann::json>& emptyQueue) {
    std::lock_guard<std::mutex> lock(incomingPacketQueueMutex);
    incomingPacketQueue.swap(emptyQueue);
}

void Network::QueueOutgoingPacket(nlohmann::json packet) {
    if (!isConnected) {
        return;
    }

    std::lock_guard<std::mutex> lock(outgoingPacketQueueMutex);
    outgoingPacketQueue.push(std::move(packet));
}

void Network::ReceiveFromServer() {
    bool wasConnected = false;
    while (isEnabled) {
        if (!isConnected) {
            networkSocket = SDLNet_TCP_Open(&networkAddress);
            if (networkSocket == nullptr) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }

            receivedData.clear();
            isConnected = true;
            wasConnected = true;
            OnConnected();
            SPDLOG_INFO("[Multiplayer] Connected to Anchor relay");
        }

        SDLNet_SocketSet socketSet = SDLNet_AllocSocketSet(1);
        if (socketSet == nullptr || SDLNet_TCP_AddSocket(socketSet, networkSocket) == -1) {
            SPDLOG_ERROR("[Multiplayer] Could not watch relay socket: {}", SDLNet_GetError());
            if (socketSet != nullptr) {
                SDLNet_FreeSocketSet(socketSet);
            }
            SDLNet_TCP_Close(networkSocket);
            networkSocket = nullptr;
            isConnected = false;
            continue;
        }

        while (isEnabled && isConnected) {
            const int ready = SDLNet_CheckSockets(socketSet, SOCKET_POLL_MS);
            if (ready == -1) {
                SPDLOG_ERROR("[Multiplayer] Socket poll failed: {}", SDLNet_GetError());
                break;
            }

            if (ready > 0 && SDLNet_SocketReady(networkSocket)) {
                char buffer[4096];
                const int received = SDLNet_TCP_Recv(networkSocket, buffer, sizeof(buffer));
                if (received <= 0) {
                    break;
                }

                receivedData.append(buffer, static_cast<size_t>(received));
                if (receivedData.size() > MAX_PACKET_BYTES) {
                    SPDLOG_ERROR("[Multiplayer] Relay packet exceeded the 1 MiB limit");
                    break;
                }

                size_t delimiter = receivedData.find('\0');
                while (delimiter != std::string::npos) {
                    HandleCompletePacket(receivedData.substr(0, delimiter));
                    receivedData.erase(0, delimiter + 1);
                    delimiter = receivedData.find('\0');
                }
            }

            if (!ProcessOutgoingPackets()) {
                break;
            }
        }

        SDLNet_FreeSocketSet(socketSet);
        if (networkSocket != nullptr) {
            SDLNet_TCP_Close(networkSocket);
            networkSocket = nullptr;
        }
        isConnected = false;
        receivedData.clear();
        {
            std::lock_guard<std::mutex> lock(outgoingPacketQueueMutex);
            outgoingPacketQueue = {};
        }
        if (wasConnected) {
            OnDisconnected();
            SPDLOG_INFO("[Multiplayer] Disconnected from Anchor relay");
        }
    }
}

void Network::HandleCompletePacket(const std::string& payload) {
    try {
        nlohmann::json packet = nlohmann::json::parse(payload);
        std::lock_guard<std::mutex> lock(incomingPacketQueueMutex);
        incomingPacketQueue.push(std::move(packet));
    } catch (const std::exception& error) {
        SPDLOG_WARN("[Multiplayer] Ignoring invalid relay packet: {}", error.what());
    }
}

bool Network::ProcessOutgoingPackets() {
    if (!isConnected || networkSocket == nullptr) {
        return false;
    }

    std::queue<nlohmann::json> packets;
    {
        std::lock_guard<std::mutex> lock(outgoingPacketQueueMutex);
        packets.swap(outgoingPacketQueue);
    }

    while (!packets.empty()) {
        const std::string serialized = packets.front().dump();
        packets.pop();
        size_t sentTotal = 0;
        const size_t bytesToSend = serialized.size() + 1;
        while (sentTotal < bytesToSend) {
            const char* data = serialized.c_str() + sentTotal;
            const size_t remaining = bytesToSend - sentTotal;
            const int sent = SDLNet_TCP_Send(networkSocket, data, static_cast<int>(remaining));
            if (sent <= 0) {
                SPDLOG_WARN("[Multiplayer] Failed to send relay packet: {}", SDLNet_GetError());
                return false;
            }
            sentTotal += static_cast<size_t>(sent);
        }
    }
    return true;
}

#endif // ENABLE_MULTIPLAYER
