#include "peer.h"

#include "network.h"
#include "peer_internal.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <chrono>
#include <errno.h>
#include <exception>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

using namespace peer_internal;

namespace {

constexpr size_t MAX_CLIENT_WORKERS = 16;

int write_all_with_idle_timeout(int fd, const char *data, size_t length,
                                int idle_timeout_ms)
{
    size_t offset = 0;
    PeerDeadline deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(idle_timeout_ms);
    while (offset < length) {
        if (wait_for_socket(fd, POLLOUT, deadline) < 0)
            return -1;
        const ssize_t written = send(fd, data + offset, length - offset,
                                     peer_send_flags());
        if (written < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (written <= 0)
            return -1;
        offset += static_cast<size_t>(written);
        deadline = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(idle_timeout_ms);
    }
    return 0;
}

void send_peer_status(int fd, const char *status)
{
    char response[32];
    const int length = snprintf(response, sizeof(response), "RGT %s\n", status);
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(response) ||
        prevent_sigpipe(fd) < 0)
        return;

    size_t offset = 0;
    while (offset < static_cast<size_t>(length)) {
        const ssize_t sent = send(fd, response + offset,
                                  static_cast<size_t>(length) - offset,
                                  peer_send_flags());
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0)
            return;
        offset += static_cast<size_t>(sent);
    }
}

void serve_connection(int fd)
{
    if (set_tcp_io_timeouts(fd, TCP_IDLE_TIMEOUT_SECONDS) < 0)
        return;
    if (prevent_sigpipe(fd) < 0)
        return;
    const PeerDeadline request_deadline = std::chrono::steady_clock::now() +
                                          std::chrono::milliseconds(TCP_CONTROL_DEADLINE_MS);

    std::string request;
    if (!read_line_until(fd, request, 128, request_deadline)) {
        send_peer_status(fd, "ERR");
        return;
    }

    std::vector<std::string> fields;
    if (!split_protocol_tokens(request, fields) || fields.size() != 2 ||
        fields[0] != "GET" || !valid_filename(fields[1].c_str())) {
        send_peer_status(fd, "ERR");
        return;
    }

    const std::string &filename = fields[1];
    const int file_fd = open(filename.c_str(), O_RDONLY | O_NOFOLLOW);
    if (file_fd < 0) {
        send_peer_status(fd, "NOK");
        return;
    }

    struct stat info;
    if (fstat(file_fd, &info) < 0 || !S_ISREG(info.st_mode) || info.st_size < 0 ||
        info.st_size > MAX_FILE_SIZE) {
        close(file_fd);
        send_peer_status(fd, "NOK");
        return;
    }

    char header[64];
    const int header_length = snprintf(header, sizeof(header), "RGT OK %lld\n",
                                       static_cast<long long>(info.st_size));
    const PeerDeadline header_deadline = std::chrono::steady_clock::now() +
                                         std::chrono::milliseconds(TCP_CONTROL_DEADLINE_MS);
    if (header_length < 0 || static_cast<size_t>(header_length) >= sizeof(header) ||
        write_all_until(fd, header, static_cast<size_t>(header_length),
                        header_deadline) < 0) {
        close(file_fd);
        return;
    }

    char buffer[16384];
    off_t remaining = info.st_size;
    while (remaining > 0) {
        const size_t wanted = remaining < static_cast<off_t>(sizeof(buffer))
                                  ? static_cast<size_t>(remaining)
                                  : sizeof(buffer);
        const ssize_t received = read(file_fd, buffer, wanted);
        if (received < 0 && errno == EINTR)
            continue;
        if (received <= 0 ||
            write_all_with_idle_timeout(fd, buffer, static_cast<size_t>(received),
                                        TCP_IDLE_TIMEOUT_MS) < 0)
            break;
        remaining -= received;
    }
    close(file_fd);
}

} // namespace

PeerServer::~PeerServer()
{
    stop();
}

bool PeerServer::start(int port, std::string &error)
{
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (port < 1 || port > 65535) {
        error = "Peer TCP port must be between 1 and 65535.";
        return false;
    }
    if (running_.load()) {
        error = "Peer TCP server is already running.";
        return false;
    }
    if (server_thread_.joinable())
        server_thread_.join();

    running_.store(true);
    std::promise<std::string> startup_promise;
    std::future<std::string> startup_result = startup_promise.get_future();
    try {
        server_thread_ = std::thread(&PeerServer::serve, this, port,
                                     std::move(startup_promise));
    } catch (const std::exception &exception) {
        running_.store(false);
        error = std::string("Could not start peer server: ") + exception.what();
        return false;
    }

    error = startup_result.get();
    if (!error.empty()) {
        if (server_thread_.joinable())
            server_thread_.join();
        return false;
    }
    return true;
}

void PeerServer::stop()
{
    {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
        {
            std::lock_guard<std::mutex> lock(workers_mutex_);
            running_.store(false);
            if (listen_fd_ >= 0)
                shutdown(listen_fd_, SHUT_RDWR);
            for (const int client_fd : active_client_fds_) {
                if (client_fd >= 0)
                    shutdown(client_fd, SHUT_RDWR);
            }
        }
        if (server_thread_.joinable())
            server_thread_.join();
    }
}

void PeerServer::remove_active_client(int fd)
{
    std::lock_guard<std::mutex> lock(workers_mutex_);
    for (int &client_fd : active_client_fds_) {
        if (client_fd == fd) {
            client_fd = -1;
            return;
        }
    }
}

void PeerServer::serve(int port, std::promise<std::string> startup_result)
{
    int listener_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listener_fd < 0) {
        running_.store(false);
        startup_result.set_value(
            std::string("Could not create peer TCP socket: ") + strerror(errno));
        return;
    }

    auto fail_start = [&](const std::string &message) {
        close(listener_fd);
        running_.store(false);
        startup_result.set_value(message);
    };

    int reuse_address = 1;
    if (setsockopt(listener_fd, SOL_SOCKET, SO_REUSEADDR,
                   &reuse_address, sizeof(reuse_address)) < 0) {
        fail_start(std::string("Could not configure peer socket: ") + strerror(errno));
        return;
    }

    const int listener_flags = fcntl(listener_fd, F_GETFL, 0);
    if (listener_flags < 0 ||
        fcntl(listener_fd, F_SETFL, listener_flags | O_NONBLOCK) < 0) {
        fail_start(std::string("Could not configure peer socket: ") + strerror(errno));
        return;
    }
    if (listener_fd >= FD_SETSIZE) {
        fail_start("Peer TCP socket exceeds the select descriptor limit.");
        return;
    }

    struct sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(static_cast<uint16_t>(port));
    if (bind(listener_fd, reinterpret_cast<const struct sockaddr *>(&address),
             sizeof(address)) < 0) {
        fail_start(std::string("Could not bind peer TCP port ") + std::to_string(port) +
                   ": " + strerror(errno));
        return;
    }
    if (listen(listener_fd, static_cast<int>(MAX_CLIENT_WORKERS)) < 0) {
        fail_start(std::string("Could not listen on peer TCP port: ") + strerror(errno));
        return;
    }

    try {
        client_workers_.clear();
        client_workers_.reserve(MAX_CLIENT_WORKERS);
        active_client_fds_.assign(MAX_CLIENT_WORKERS, -1);
    } catch (const std::exception &exception) {
        fail_start(std::string("Could not prepare peer workers: ") + exception.what());
        return;
    }

    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        listen_fd_ = listener_fd;
    }
    startup_result.set_value("");

    while (running_.load()) {
        for (auto it = client_workers_.begin(); it != client_workers_.end();) {
            if ((*it)->done.load(std::memory_order_acquire)) {
                if ((*it)->thread.joinable())
                    (*it)->thread.join();
                it = client_workers_.erase(it);
            } else {
                ++it;
            }
        }

        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listener_fd, &readable);
        struct timeval timeout = {1, 0};
        const int ready = select(listener_fd + 1, &readable, nullptr, nullptr, &timeout);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            if (running_.load())
                perror("select on peer server socket");
            break;
        }
        if (ready == 0 || !FD_ISSET(listener_fd, &readable))
            continue;

        const int client_fd = accept(listener_fd, nullptr, nullptr);
        if (client_fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            if (running_.load())
                perror("accept on peer server socket");
            break;
        }

        bool reject_busy = false;
        bool reject_request = false;
        bool close_without_reply = false;
        {
            std::lock_guard<std::mutex> lock(workers_mutex_);
            if (!running_.load()) {
                close_without_reply = true;
            } else {
                for (auto it = client_workers_.begin(); it != client_workers_.end();) {
                    if ((*it)->done.load(std::memory_order_acquire)) {
                        if ((*it)->thread.joinable())
                            (*it)->thread.join();
                        it = client_workers_.erase(it);
                    } else {
                        ++it;
                    }
                }

                int client_slot = -1;
                for (size_t i = 0; i < active_client_fds_.size(); ++i) {
                    if (active_client_fds_[i] < 0) {
                        client_slot = static_cast<int>(i);
                        break;
                    }
                }
                if (client_workers_.size() >= MAX_CLIENT_WORKERS || client_slot < 0) {
                    reject_busy = true;
                } else {
                    active_client_fds_[static_cast<size_t>(client_slot)] = client_fd;
                    try {
                        auto client = std::make_shared<ClientWorker>();
                        client_workers_.push_back(client);
                        try {
                            client->thread = std::thread([this, client_fd, client]() {
                                try {
                                    serve_connection(client_fd);
                                } catch (...) {
                                    send_peer_status(client_fd, "ERR");
                                }
                                remove_active_client(client_fd);
                                close(client_fd);
                                client->done.store(true, std::memory_order_release);
                            });
                        } catch (...) {
                            client_workers_.pop_back();
                            active_client_fds_[static_cast<size_t>(client_slot)] = -1;
                            reject_request = true;
                        }
                    } catch (...) {
                        active_client_fds_[static_cast<size_t>(client_slot)] = -1;
                        reject_request = true;
                    }
                }
            }
        }
        if (close_without_reply || reject_busy || reject_request) {
            if (!close_without_reply)
                send_peer_status(client_fd, reject_busy ? "NOK" : "ERR");
            close(client_fd);
        }
    }

    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        running_.store(false);
        for (const int client_fd : active_client_fds_) {
            if (client_fd >= 0)
                shutdown(client_fd, SHUT_RDWR);
        }
        if (listen_fd_ == listener_fd) {
            close(listen_fd_);
            listen_fd_ = -1;
        }
    }

    for (const auto &client : client_workers_) {
        if (client->thread.joinable())
            client->thread.join();
    }
    client_workers_.clear();
}
