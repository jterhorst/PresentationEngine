// Unix-domain socket transport (CONTRACTS.md, "Transports and framing"):
// each frame is a 4-byte big-endian length then one serialized message.
// One IO thread does all socket work; complete frames are posted to the
// engine thread, and sends from the engine thread are queued for the IO thread.
//
// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace engine {

class SocketServer {
public:
    using ClientId = uint64_t;
    static constexpr size_t kMaxFrame = 16u << 20;  // 16 MiB

    // Called on the engine thread.
    class Handler {
    public:
        virtual ~Handler() = default;
        virtual void client_connected(ClientId id) = 0;
        virtual void client_message(ClientId id, const std::string& bytes) = 0;
        virtual void client_disconnected(ClientId id) = 0;
    };

    ~SocketServer();
    bool listen(const std::string& path, Handler* handler, std::string& error);
    void stop();

    // Any thread. Frames are sent in order per client.
    void send(ClientId id, const std::string& message);
    void disconnect(ClientId id);  // after queued sends drain

    const std::string& path() const { return path_; }

private:
    struct Client {
        int fd = -1;
        std::string in;
        std::string out;
        bool closing = false;
    };
    void run();
    void wake();
    void post(void (*fn)(SocketServer*, ClientId, std::string*), ClientId id, std::string* bytes);

    std::string path_;
    Handler* handler_ = nullptr;
    int listen_fd_ = -1;
    int wake_pipe_[2] = {-1, -1};
    std::thread io_;
    std::atomic<bool> running_{false};
    std::mutex mu_;
    std::map<ClientId, Client> clients_;
    ClientId next_id_ = 1;
};

}  // namespace engine
