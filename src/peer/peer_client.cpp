#include "peer.h"

#include "network.h"
#include "peer_internal.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <chrono>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace peer_internal;

namespace {

int write_all(int fd, const char *data, size_t length)
{
    size_t offset = 0;
    while (offset < length) {
        const ssize_t written = write(fd, data + offset, length - offset);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return -1;
        offset += static_cast<size_t>(written);
    }
    return 0;
}

bool parse_file_size(const std::string &text, unsigned long long &value)
{
    if (text.empty() || text.size() > 8)
        return false;
    value = 0;
    for (const unsigned char character : text) {
        if (character < '0' || character > '9')
            return false;
        value = value * 10 + static_cast<unsigned long long>(character - '0');
        if (value > static_cast<unsigned long long>(MAX_FILE_SIZE))
            return false;
    }
    return true;
}

bool connect_ipv4(const std::string &ip, int port, int &fd, std::string &error)
{
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, ip.c_str(), &address.sin_addr) != 1) {
        error = "Invalid peer IPv4 address.";
        return false;
    }

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        error = std::string("Could not create TCP socket: ") + strerror(errno);
        return false;
    }
    if (prevent_sigpipe(fd) < 0) {
        error = std::string("Could not configure peer TCP socket: ") + strerror(errno);
        close(fd);
        fd = -1;
        return false;
    }
    if (connect_tcp_with_timeout(fd, &address, 10000) < 0) {
        error = std::string("Could not connect to peer: ") + strerror(errno);
        close(fd);
        fd = -1;
        return false;
    }
    return true;
}

} // namespace

int download_peer_file(const std::string &peer_ip, int peer_port,
                       const std::string &filename,
                       const std::string &destination,
                       unsigned long long *received_size,
                       std::string &error)
{
    if (!valid_filename(filename.c_str())) {
        error = "Invalid remote filename.";
        return -1;
    }
    if (!valid_filename(destination.c_str())) {
        error = "Invalid destination filename.";
        return -1;
    }
    if (peer_port < 1 || peer_port > 65535) {
        error = "Peer TCP port must be between 1 and 65535.";
        return -1;
    }

    int socket_fd = -1;
    if (!connect_ipv4(peer_ip, peer_port, socket_fd, error))
        return -1;

    if (set_tcp_io_timeouts(socket_fd, TCP_IDLE_TIMEOUT_SECONDS) < 0) {
        error = std::string("Could not configure peer socket timeout: ") + strerror(errno);
        close(socket_fd);
        return -1;
    }

    const std::string request = "GET " + filename + "\n";
    const PeerDeadline deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(TCP_CONTROL_DEADLINE_MS);
    if (write_all_until(socket_fd, request.data(), request.size(), deadline) < 0) {
        error = std::string("Could not send download request: ") + strerror(errno);
        close(socket_fd);
        return -1;
    }
    shutdown(socket_fd, SHUT_WR);

    std::string response;
    if (!read_line_until(socket_fd, response, 128, deadline)) {
        error = "Peer sent an incomplete response.";
        close(socket_fd);
        return -1;
    }

    std::vector<std::string> fields;
    if (!split_protocol_tokens(response, fields) || fields.size() < 2 ||
        fields[0] != "RGT") {
        error = "Peer sent an invalid file header.";
        close(socket_fd);
        return -1;
    }
    if (fields[1] != "OK") {
        error = fields[1] == "NOK" ? "Peer does not have that file." :
                fields[1] == "ERR" ? "Peer rejected the request." :
                "Peer sent an invalid transfer status.";
        if (fields.size() != 2)
            error = "Peer sent an invalid error response.";
        close(socket_fd);
        return -1;
    }
    unsigned long long file_size = 0;
    if (fields.size() != 3 || !parse_file_size(fields[2], file_size)) {
        error = "Peer sent an invalid file size.";
        close(socket_fd);
        return -1;
    }

    const int output_fd = open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (output_fd < 0) {
        error = std::string("Cannot create destination file ") + destination +
                ": " + strerror(errno);
        close(socket_fd);
        return -1;
    }

    char buffer[16384];
    unsigned long long remaining = file_size;
    while (remaining > 0) {
        const size_t wanted = remaining < static_cast<unsigned long long>(sizeof(buffer))
                                  ? static_cast<size_t>(remaining)
                                  : sizeof(buffer);
        const ssize_t received = read(socket_fd, buffer, wanted);
        if (received < 0 && errno == EINTR)
            continue;
        if (received <= 0) {
            error = "Peer disconnected before the complete file arrived.";
            close(socket_fd);
            close(output_fd);
            unlink(destination.c_str());
            return -1;
        }
        if (write_all(output_fd, buffer, static_cast<size_t>(received)) < 0) {
            error = std::string("Could not write downloaded file: ") + strerror(errno);
            close(socket_fd);
            close(output_fd);
            unlink(destination.c_str());
            return -1;
        }
        remaining -= received;
    }

    close(socket_fd);
    if (close(output_fd) < 0) {
        error = std::string("Could not finish downloaded file: ") + strerror(errno);
        unlink(destination.c_str());
        return -1;
    }
    if (received_size != nullptr)
        *received_size = file_size;
    return 0;
}
