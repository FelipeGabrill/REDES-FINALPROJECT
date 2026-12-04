#include "network.h"
#include "console.h"
#include "scoped_fd.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <sys/socket.h>
#include <sys/time.h>
#include <system_error>
#include <unistd.h>

namespace {

    // Lê byte a byte até '\n' (ou também até ' ', se stop_at_space) e devolve o separador.
    // Ler um byte por vez garante que nada depois do separador é consumido.
    int read_until(int fd, std::string &text, size_t max_length, bool stop_at_space)
    {
        text.clear();
        char c;
        while (read_exact(fd, &c, 1) == 0) {
            if (c == '\n' || (stop_at_space && c == ' '))
                return c;
            if (text.size() == max_length)
                return -1;
            text.push_back(c);
        }
        return -1;
    }
} // namespace

int make_server_address(struct sockaddr_in *address, const char *ip, int port)
{
    *address = {};
    address->sin_family = AF_INET;
    address->sin_port = htons(static_cast<uint16_t>(port));
    if (port < 1 || port > 65535 || inet_pton(AF_INET, ip, &address->sin_addr) != 1)
        return -1;
    return 0;
}

int set_timeouts(int fd, int seconds)
{
    struct timeval timeout = {};
    timeout.tv_sec = seconds;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0)
        return -1;
    return 0;
}

int create_udp_socket(void)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0 && set_timeouts(fd, UDP_TIMEOUT_SECONDS) == 0)
        return fd;
    say_errno("UDP socket");
    if (fd >= 0)
        close(fd);
    return -1;
}

int send_request(int fd, const struct sockaddr_in *server,
                 const std::string &request, std::string &reply)
{
    reply.clear();
    if (sendto(fd, request.data(), request.size(), 0,
               reinterpret_cast<const struct sockaddr *>(server), sizeof(*server)) < 0) {
        say_errno("sendto Directory Server");
        return -1;
    }

    // A maior resposta (RLS com 50 nomes) tem cerca de 1,3 KB.
    char buffer[4096];
    ssize_t received;
    do {
        received = recvfrom(fd, buffer, sizeof(buffer), 0, nullptr, nullptr);
    } while (received < 0 && errno == EINTR);
    if (received < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            say_error("No reply from Directory Server (timeout).\n");
        else
            say_errno("recvfrom Directory Server");
        return -1;
    }
    // Toda resposta termina em '\n'; sem ele, a mensagem veio cortada ou malformada.
    if (received == 0 || buffer[received - 1] != '\n') {
        say_error("Malformed UDP reply from Directory Server.\n");
        return -1;
    }
    reply.assign(buffer, static_cast<size_t>(received));
    return 0;
}

int tcp_connect(const struct sockaddr_in *address)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    // No Linux, o SO_SNDTIMEO também limita o connect(), que então devolve EINPROGRESS.
    if (set_timeouts(fd, TCP_TIMEOUT_SECONDS) < 0 ||
        connect(fd, reinterpret_cast<const struct sockaddr *>(address),
                sizeof(*address)) < 0) {
        const int saved_errno = errno == EINPROGRESS ? ETIMEDOUT : errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }
    return fd;
}

int tcp_exchange(const struct sockaddr_in *server, const std::string &request,
                 std::string &reply)
{
    ScopedFd fd(tcp_connect(server));
    if (fd.get() < 0) {
        say_errno("TCP connect to Directory Server");
        return -1;
    }
    // A resposta (RVR) não tem tamanho máximo no protocolo: é lida até ao '\n', sem limite.
    if (write_all(fd.get(), request.data(), request.size()) < 0 ||
        read_line(fd.get(), reply, SIZE_MAX) < 0) {
        say_error("No complete TCP reply from Directory Server "
                  "(connection closed or timed out).\n");
        return -1;
    }
    return 0;
}

int tcp_listen(int port, std::string &error)
{
    struct sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(static_cast<uint16_t>(port));

    // Listener bloqueante: a thread do servidor fica parada no accept() até chegar alguém.
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    const int reuse = 1;
    if (fd < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0 ||
        bind(fd, reinterpret_cast<const struct sockaddr *>(&address), sizeof(address)) < 0 ||
        listen(fd, SOMAXCONN) < 0) {
        error = "Could not listen on peer TCP port " + std::to_string(port) + ": " +
                std::generic_category().message(errno);
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

int write_all(int fd, const char *data, size_t length)
{
    while (length > 0) {
        const ssize_t written = write(fd, data, length);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return -1;
        data += written;
        length -= static_cast<size_t>(written);
    }
    return 0;
}

int read_exact(int fd, char *data, size_t length)
{
    while (length > 0) {
        const ssize_t count = read(fd, data, length);
        if (count < 0 && errno == EINTR)
            continue;
        // count == 0: o outro lado fechou antes de enviar tudo.
        if (count <= 0)
            return -1;
        data += count;
        length -= static_cast<size_t>(count);
    }
    return 0;
}

int read_line(int fd, std::string &line, size_t max_length)
{
    return read_until(fd, line, max_length, false) < 0 ? -1 : 0;
}

int read_word(int fd, std::string &word, size_t max_length)
{
    return read_until(fd, word, max_length, true);
}
