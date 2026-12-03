// SPDX-License-Identifier: MPL-2.0
#include "engined/socket_server.h"

#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <memory>
#include <vector>

namespace engine {

namespace {

struct Posted {
    SocketServer* server;
    void (*fn)(SocketServer*, SocketServer::ClientId, std::string*);
    SocketServer::ClientId id;
    std::string* bytes;
};

void set_nonblocking(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }

}  // namespace

SocketServer::~SocketServer() { stop(); }

bool SocketServer::listen(const std::string& path, Handler* handler, std::string& error) {
    handler_ = handler;
    path_ = path;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) {
        error = "socket path too long";
        return false;
    }
    std::strncpy(addr.sun_path, path.c_str(), sizeof addr.sun_path - 1);
    ::unlink(path.c_str());  // a stale socket from a previous run
    listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd_ < 0 || ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
        ::listen(listen_fd_, 16) != 0) {
        error = std::string("listen: ") + std::strerror(errno);
        return false;
    }
    ::chmod(path.c_str(), 0600);  // this user only: local clients, no pairing on this transport
    set_nonblocking(listen_fd_);
    if (::pipe(wake_pipe_) != 0) {
        error = "pipe failed";
        return false;
    }
    set_nonblocking(wake_pipe_[0]);
    running_ = true;
    io_ = std::thread([this] { run(); });
    return true;
}

void SocketServer::stop() {
    if (!running_.exchange(false)) return;
    wake();
    if (io_.joinable()) io_.join();
    std::lock_guard lock(mu_);
    for (auto& [id, c] : clients_) ::close(c.fd);
    clients_.clear();
    ::close(listen_fd_);
    ::close(wake_pipe_[0]);
    ::close(wake_pipe_[1]);
    ::unlink(path_.c_str());
}

void SocketServer::wake() {
    const char b = 1;
    (void)::write(wake_pipe_[1], &b, 1);
}

void SocketServer::send(ClientId id, const std::string& message) {
    {
        std::lock_guard lock(mu_);
        auto it = clients_.find(id);
        if (it == clients_.end() || it->second.closing) return;
        const uint32_t n = static_cast<uint32_t>(message.size());
        const char header[4] = {static_cast<char>(n >> 24), static_cast<char>(n >> 16), static_cast<char>(n >> 8),
                                static_cast<char>(n)};
        it->second.out.append(header, 4);
        it->second.out.append(message);
    }
    wake();
}

void SocketServer::disconnect(ClientId id) {
    {
        std::lock_guard lock(mu_);
        auto it = clients_.find(id);
        if (it != clients_.end()) it->second.closing = true;
    }
    wake();
}

void SocketServer::post(void (*fn)(SocketServer*, ClientId, std::string*), ClientId id, std::string* bytes) {
    dispatch_async_f(dispatch_get_main_queue(), new Posted{this, fn, id, bytes}, [](void* ctx) {
        std::unique_ptr<Posted> p(static_cast<Posted*>(ctx));
        p->fn(p->server, p->id, p->bytes);
    });
}

void SocketServer::run() {
    std::vector<pollfd> fds;
    std::vector<ClientId> ids;
    while (running_) {
        fds.clear();
        ids.clear();
        fds.push_back({listen_fd_, POLLIN, 0});
        fds.push_back({wake_pipe_[0], POLLIN, 0});
        {
            std::lock_guard lock(mu_);
            for (auto& [id, c] : clients_) {
                short ev = POLLIN;
                if (!c.out.empty()) ev |= POLLOUT;
                fds.push_back({c.fd, ev, 0});
                ids.push_back(id);
            }
        }
        if (::poll(fds.data(), fds.size(), 1000) < 0 && errno != EINTR) break;
        if (fds[1].revents & POLLIN) {
            char buf[64];
            while (::read(wake_pipe_[0], buf, sizeof buf) > 0) {
            }
        }
        if (fds[0].revents & POLLIN) {
            for (;;) {
                const int fd = ::accept(listen_fd_, nullptr, nullptr);
                if (fd < 0) break;
                set_nonblocking(fd);
                int one = 1;
                ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
                ClientId id;
                {
                    std::lock_guard lock(mu_);
                    id = next_id_++;
                    clients_[id].fd = fd;
                }
                post([](SocketServer* s, ClientId id, std::string*) { s->handler_->client_connected(id); }, id, nullptr);
            }
        }
        for (size_t i = 2; i < fds.size(); ++i) {
            const ClientId id = ids[i - 2];
            bool dead = (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
            std::vector<std::string*> frames;
            {
                std::lock_guard lock(mu_);
                auto it = clients_.find(id);
                if (it == clients_.end()) continue;
                Client& c = it->second;
                if (fds[i].revents & POLLIN) {
                    char buf[65536];
                    for (;;) {
                        const ssize_t n = ::read(c.fd, buf, sizeof buf);
                        if (n > 0) c.in.append(buf, static_cast<size_t>(n));
                        else {
                            if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) dead = true;
                            break;
                        }
                    }
                    while (c.in.size() >= 4) {
                        const auto* h = reinterpret_cast<const unsigned char*>(c.in.data());
                        const size_t len = (size_t(h[0]) << 24) | (size_t(h[1]) << 16) | (size_t(h[2]) << 8) | h[3];
                        if (len > kMaxFrame) {
                            dead = true;  // protocol violation
                            break;
                        }
                        if (c.in.size() < 4 + len) break;
                        frames.push_back(new std::string(c.in, 4, len));
                        c.in.erase(0, 4 + len);
                    }
                }
                if (!dead && !c.out.empty() && (fds[i].revents & POLLOUT)) {
                    const ssize_t n = ::write(c.fd, c.out.data(), c.out.size());
                    if (n > 0) c.out.erase(0, static_cast<size_t>(n));
                    else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) dead = true;
                }
                if (c.closing && c.out.empty()) dead = true;
                if (dead) {
                    ::close(c.fd);
                    clients_.erase(it);
                }
            }
            for (std::string* f : frames)
                post([](SocketServer* s, ClientId id, std::string* b) {
                    std::unique_ptr<std::string> bytes(b);
                    s->handler_->client_message(id, *bytes);
                }, id, f);
            if (dead) post([](SocketServer* s, ClientId id, std::string*) { s->handler_->client_disconnected(id); }, id, nullptr);
        }
    }
}

}  // namespace engine
