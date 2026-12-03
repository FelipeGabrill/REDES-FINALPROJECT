#include "peer.h"

#include "network.h"
#include "peer_internal.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <chrono>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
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
    if (connect_tcp_with_timeout(fd, &address, 10000) < 0) {
        error = std::string("Could not connect to peer: ") + strerror(errno);
        close(fd);
        fd = -1;
        return false;
    }
    return true;
}

bool read_peer_response_header(int socket_fd, const PeerDeadline &deadline,
                               unsigned long long &file_size,
                               std::string &error)
{
    std::string response;
    if (!read_line_until(socket_fd, response, 128, deadline)) {
        error = "Peer sent an incomplete response.";
        return false;
    }

    std::vector<std::string> fields;
    if (!split_protocol_tokens(response, fields) || fields.size() < 2 ||
        fields[0] != "RGT") {
        error = "Peer sent an invalid file header.";
        return false;
    }
    if (fields[1] != "OK") {
        error = fields[1] == "NOK" ? "Peer does not have that file." :
                fields[1] == "ERR" ? "Peer rejected the request." :
                "Peer sent an invalid transfer status.";
        if (fields.size() != 2)
            error = "Peer sent an invalid error response.";
        return false;
    }
    if (fields.size() != 3 || !parse_file_size(fields[2], file_size)) {
        error = "Peer sent an invalid file size.";
        return false;
    }
    return true;
}

bool receive_file_contents(int socket_fd, int output_fd,
                           unsigned long long file_size, std::string &error)
{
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
            return false;
        }
        if (write_all(output_fd, buffer, static_cast<size_t>(received)) < 0) {
            error = std::string("Could not write downloaded file: ") + strerror(errno);
            return false;
        }
        remaining -= static_cast<unsigned long long>(received);
    }
    return true;
}

} // namespace

int download_peer_file(const std::string &peer_ip, int peer_port,
                       const std::string &filename,
                       const std::string &destination,
                       unsigned long long expected_size,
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

    int connected_socket = -1;
    if (!connect_ipv4(peer_ip, peer_port, connected_socket, error))
        return -1;
    ScopedFd socket_fd(connected_socket);

    if (set_tcp_receive_timeout(socket_fd.get(), TCP_IDLE_TIMEOUT_SECONDS) < 0) {
        error = std::string("Could not configure peer receive timeout: ") + strerror(errno);
        return -1;
    }

    const std::string request = "GET " + filename + "\n";
    const PeerDeadline deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(TCP_CONTROL_DEADLINE_MS);
    if (write_all_until(socket_fd.get(), request.data(), request.size(), deadline) < 0) {
        error = std::string("Could not send download request: ") + strerror(errno);
        return -1;
    }
    shutdown(socket_fd.get(), SHUT_WR);

    unsigned long long file_size = 0;
    if (!read_peer_response_header(socket_fd.get(), deadline, file_size, error))
        return -1;
    if (file_size != expected_size) {
        error = "Peer file size mismatch: Directory Server announced " +
                std::to_string(expected_size) + " bytes, peer announced " +
                std::to_string(file_size) + " bytes.";
        return -1;
    }

    ScopedFd output_fd(open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644));
    if (output_fd.get() < 0) {
        error = std::string("Cannot create destination file ") + destination +
                ": " + strerror(errno);
        return -1;
    }

    if (!receive_file_contents(socket_fd.get(), output_fd.get(), file_size, error)) {
        socket_fd.close();
        output_fd.close();
        unlink(destination.c_str());
        return -1;
    }

    socket_fd.close();
    if (output_fd.close() < 0) {
        error = std::string("Could not finish downloaded file: ") + strerror(errno);
        unlink(destination.c_str());
        return -1;
    }
    return 0;
}
