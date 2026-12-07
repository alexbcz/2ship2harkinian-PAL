#ifndef NETWORK_H
#define NETWORK_H

#ifdef ENABLE_MULTIPLAYER

#include <SDL2/SDL_net.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <mutex>
#include <queue>
#include <string>
#include <thread>

class Network {
  private:
    IPaddress networkAddress{};
    TCPsocket networkSocket = nullptr;
    std::thread receiveThread;
    std::string receivedData;
    std::mutex incomingPacketQueueMutex;
    std::queue<nlohmann::json> incomingPacketQueue;
    std::mutex outgoingPacketQueueMutex;
    std::queue<nlohmann::json> outgoingPacketQueue;

    void ReceiveFromServer();
    void HandleCompletePacket(const std::string& payload);
    bool ProcessOutgoingPackets();

  public:
    virtual ~Network() = default;
    std::atomic<bool> isEnabled{ false };
    std::atomic<bool> isConnected{ false };

    bool Enable(const char* host, uint16_t port);
    void Disable();
    virtual void OnConnected();
    virtual void OnDisconnected();

    void SwapIncomingPacketQueue(std::queue<nlohmann::json>& emptyQueue);
    void QueueOutgoingPacket(nlohmann::json packet);
};

#endif // ENABLE_MULTIPLAYER
#endif // NETWORK_H
