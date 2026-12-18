#ifdef ENABLE_MULTIPLAYER

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "Stream.h"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
#include <wincrypt.h>
#endif

#include <algorithm>
#include <array>
#include <limits>
#include <string_view>

namespace CoopTransport {
namespace {
using namespace std::chrono_literals;
#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket InvalidSocket = INVALID_SOCKET;
using AddressLength = int;
void CloseSocket(Socket socket) {
    closesocket(socket);
}
bool NonBlocking(Socket socket) {
    u_long mode = 1;
    return ioctlsocket(socket, FIONBIO, &mode) == 0;
}
bool WouldBlock() {
    const auto error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS || error == WSAEINTR;
}
int Poll(Socket socket, bool write, int ms) {
    WSAPOLLFD fd{ socket, static_cast<short>(write ? POLLWRNORM : POLLRDNORM), 0 };
    return WSAPoll(&fd, 1, ms);
}
bool InitSockets() {
    static const bool ready = [] {
        WSADATA data{};
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return ready;
}
#else
using Socket = int;
constexpr Socket InvalidSocket = -1;
using AddressLength = socklen_t;
void CloseSocket(Socket socket) {
    close(socket);
}
bool NonBlocking(Socket socket) {
    const int flags = fcntl(socket, F_GETFL);
    return flags >= 0 && fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0;
}
bool WouldBlock() {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS || errno == EINTR;
}
int Poll(Socket socket, bool write, int ms) {
    pollfd fd{ socket, static_cast<short>(write ? POLLOUT : POLLIN), 0 };
    return poll(&fd, 1, ms);
}
bool InitSockets() {
    // OpenSSL socket writes can raise SIGPIPE. Block it on this worker only.
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGPIPE);
    return pthread_sigmask(SIG_BLOCK, &signals, nullptr) == 0;
}
#endif

bool Wait(Socket socket, bool write, Clock::time_point deadline, const Cancelled& cancelled) {
    while (!cancelled() && Clock::now() < deadline) {
        const int result = Poll(socket, write, 25);
        if (result > 0) {
            return true;
        }
        if (result < 0 && !WouldBlock()) {
            return false;
        }
    }
    return false;
}

SSL_CTX* ClientContext() {
    thread_local const std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context(
        []() -> SSL_CTX* {
            SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
            if (!ctx) {
                return nullptr;
            }
            if (!SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) || !SSL_CTX_set_default_verify_paths(ctx)) {
                SSL_CTX_free(ctx);
                return nullptr;
            }
            SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
#ifdef __ANDROID__
            SSL_CTX_load_verify_locations(ctx, nullptr, "/system/etc/security/cacerts");
            SSL_CTX_load_verify_locations(ctx, nullptr, "/apex/com.android.conscrypt/cacerts");
            ERR_clear_error();
#endif
#ifdef _WIN32
            if (HCERTSTORE store = CertOpenSystemStoreA(0, "ROOT")) {
                PCCERT_CONTEXT cert = nullptr;
                while ((cert = CertEnumCertificatesInStore(store, cert)) != nullptr) {
                    const unsigned char* der = cert->pbCertEncoded;
                    X509* x509 = d2i_X509(nullptr, &der, cert->cbCertEncoded);
                    if (x509 != nullptr) {
                        X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx), x509);
                        X509_free(x509);
                    }
                }
                CertCloseStore(store, 0);
                ERR_clear_error();
            }
#endif
            return ctx;
        }(),
        SSL_CTX_free);
    return context.get();
}
} // namespace

struct Stream::State {
    Socket socket = InvalidSocket;
    std::unique_ptr<SSL, decltype(&SSL_free)> tls{ nullptr, SSL_free };
    bool readNeedsWrite = false;
    ~State() {
        tls.reset();
        if (socket != InvalidSocket) {
            CloseSocket(socket);
        }
    }
};

Stream::Stream() : state(std::make_unique<State>()) {
}
Stream::~Stream() = default;

bool ValidEndpoint(const Endpoint& endpoint) {
    if (endpoint.host.empty() || endpoint.host.size() > 253 || endpoint.port == 0) {
        return false;
    }
    if (endpoint.localPlaintext) {
        return endpoint.host == "127.0.0.1" || endpoint.host == "::1";
    }
    return std::ranges::all_of(endpoint.host, [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' ||
               c == ':';
    });
}

bool Stream::Open(const Endpoint& endpoint, const Cancelled& cancelled, std::string& error) {
    if (!ValidEndpoint(endpoint)) {
        error = "Enter a valid Anchor host and port. Local plaintext requires 127.0.0.1 or ::1.";
        return false;
    }
    if (!InitSockets()) {
        error = "Could not initialize multiplayer sockets.";
        return false;
    }
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (endpoint.localPlaintext) {
        hints.ai_flags = AI_NUMERICHOST;
    }
    addrinfo* addresses = nullptr;
    const auto service = std::to_string(endpoint.port);
    const auto deadline = Clock::now() + 5s;
    if (getaddrinfo(endpoint.host.c_str(), service.c_str(), &hints, &addresses) != 0) {
        error = "Could not resolve the Anchor host.";
        return false;
    }
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> list(addresses, freeaddrinfo);
    for (auto* address = list.get(); address && !cancelled() && Clock::now() < deadline; address = address->ai_next) {
        const auto socket = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (socket == InvalidSocket) {
            continue;
        }
        if (NonBlocking(socket)) {
            int noDelay = 1;
            setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
            if (connect(socket, address->ai_addr, static_cast<AddressLength>(address->ai_addrlen)) == 0) {
                state->socket = socket;
                break;
            }
            if (WouldBlock() && Wait(socket, true, std::min(deadline, Clock::now() + 1500ms), cancelled)) {
                int status = 0;
                AddressLength length = sizeof(status);
                if (getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&status), &length) == 0 &&
                    status == 0) {
                    state->socket = socket;
                    break;
                }
            }
        }
        CloseSocket(socket);
    }
    if (state->socket == InvalidSocket) {
        error = "Could not connect to Anchor. Check the server address and port.";
        return false;
    }
    if (endpoint.localPlaintext) {
        return true;
    }

    auto* context = ClientContext();
    state->tls.reset(context == nullptr ? nullptr : SSL_new(context));
    auto* tls = state->tls.get();
    error = "Could not verify or negotiate Anchor TLS. Check the hostname and trusted certificate.";
    if (tls == nullptr || SSL_set_fd(tls, static_cast<int>(state->socket)) != 1) {
        return false;
    }
    std::array<uint8_t, 16> ip{};
    if (inet_pton(AF_INET, endpoint.host.c_str(), ip.data()) == 1 ||
        inet_pton(AF_INET6, endpoint.host.c_str(), ip.data()) == 1) {
        if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(tls), endpoint.host.c_str()) != 1) {
            return false;
        }
    } else {
        SSL_set_hostflags(tls, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
        if (SSL_set1_host(tls, endpoint.host.c_str()) != 1 ||
            SSL_set_tlsext_host_name(tls, endpoint.host.c_str()) != 1) {
            return false;
        }
    }
    const auto handshakeEnd = Clock::now() + 5s;
    while (!cancelled() && Clock::now() < handshakeEnd) {
        ERR_clear_error();
        const int result = SSL_connect(tls);
        if (result == 1) {
            error.clear();
            return true;
        }
        const int want = SSL_get_error(tls, result);
        if ((want != SSL_ERROR_WANT_READ && want != SSL_ERROR_WANT_WRITE) ||
            !Wait(state->socket, want == SSL_ERROR_WANT_WRITE, handshakeEnd, cancelled)) {
            return false;
        }
    }
    return false;
}

int Stream::Read(std::span<uint8_t> data) {
    if (auto* tls = state->tls.get()) {
        ERR_clear_error();
        size_t count = 0;
        const int result = SSL_read_ex(tls, data.data(), data.size(), &count);
        if (result == 1) {
            state->readNeedsWrite = false;
            return static_cast<int>(count);
        }
        const int want = SSL_get_error(tls, result);
        state->readNeedsWrite = want == SSL_ERROR_WANT_WRITE;
        if (want == SSL_ERROR_WANT_READ || state->readNeedsWrite) {
            return 0;
        }
        return want == SSL_ERROR_ZERO_RETURN ? PeerClosed : ReadFailed;
    }
    const auto result = recv(state->socket, reinterpret_cast<char*>(data.data()), static_cast<int>(data.size()), 0);
    if (result >= 0) {
        return result == 0 ? PeerClosed : static_cast<int>(result);
    }
    return WouldBlock() ? 0 : ReadFailed;
}

size_t Stream::Write(std::span<const uint8_t> data, Clock::time_point deadline, const Cancelled& cancelled) {
    const auto initial = data.size();
    while (!data.empty() && !cancelled() && Clock::now() < deadline) {
        if (auto* tls = state->tls.get()) {
            ERR_clear_error();
            size_t count = 0;
            const int result = SSL_write_ex(tls, data.data(), data.size(), &count);
            if (result == 1) {
                data = data.subspan(count);
                continue;
            }
            const int want = SSL_get_error(tls, result);
            if ((want != SSL_ERROR_WANT_READ && want != SSL_ERROR_WANT_WRITE) ||
                !Wait(state->socket, want == SSL_ERROR_WANT_WRITE, deadline, cancelled)) {
                break;
            }
        } else {
            const auto sent =
                send(state->socket, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0);
            if (sent > 0) {
                data = data.subspan(static_cast<size_t>(sent));
                continue;
            }
            if (sent == 0 || !WouldBlock() || !Wait(state->socket, true, deadline, cancelled)) {
                break;
            }
        }
    }
    return initial - data.size();
}

void Stream::WaitRead(std::chrono::milliseconds timeout) {
    if (state->readNeedsWrite || !state->tls || SSL_pending(state->tls.get()) == 0) {
        Poll(state->socket, state->readNeedsWrite, static_cast<int>(timeout.count()));
    }
}
} // namespace CoopTransport
#endif
