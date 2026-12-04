#include "network.h"
#include "scoped_fd.h"

#include <arpa/inet.h>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

constexpr int TCP_CONTROL_TIMEOUT_MS = 30000;
constexpr int TCP_CONNECT_TIMEOUT_MS = 10000;
using TcpDeadline = std::chrono::steady_clock::time_point;

// Calcula o tempo que resta sem reiniciar o prazo absoluto da operação.
int remaining_ms(const TcpDeadline &deadline)
{
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
        errno = ETIMEDOUT;
        return 0;
    }
    return static_cast<int>(
        std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count());
}

// Aguarda leitura ou escrita até ao prazo e devolve erros de poll ao chamador.
int wait_for_socket(int fd, short events, const TcpDeadline &deadline)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }

    while (true) {
        const int timeout_ms = remaining_ms(deadline);
        if (timeout_ms == 0)
            return -1;

        struct pollfd descriptor = {fd, events, 0};
        const int ready = poll(&descriptor, 1, timeout_ms);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            return -1;
        if (ready == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (descriptor.revents & POLLNVAL) {
            errno = EBADF;
            return -1;
        }
        // POLLERR/POLLHUP devolvem o controle para que recv/send capture o erro específico.
        if (descriptor.revents & (events | POLLERR | POLLHUP))
            return 0;
    }
}

// Envia todos os bytes, incluindo quando send() escreve apenas parte do pedido.
int write_all_until(int fd, const char *data, size_t length,
                    const TcpDeadline &deadline)
{
    size_t sent = 0;
    while (sent < length) {
        if (wait_for_socket(fd, POLLOUT, deadline) < 0)
            return -1;

        const ssize_t count = send(fd, data + sent, length - sent, 0);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (count < 0)
            return -1;
        if (count == 0) {
            errno = EPIPE;
            return -1;
        }
        sent += static_cast<size_t>(count);
    }
    return 0;
}

// Lê a resposta TCP até à primeira nova linha, respeitando o prazo de controle.
int read_tcp_reply(int fd, std::string &reply, const TcpDeadline &deadline)
{
    char buffer[4096];
    while (true) {
        if (wait_for_socket(fd, POLLIN, deadline) < 0) {
            perror("read from Directory Server");
            reply.clear();
            return -1;
        }

        const ssize_t count = recv(fd, buffer, sizeof(buffer), 0);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (count < 0) {
            perror("read from Directory Server");
            reply.clear();
            return -1;
        }
        if (count == 0) {
            // Fechar antes da nova linha significa que a resposta chegou incompleta.
            fprintf(stderr, "Incomplete TCP reply from Directory Server.\n");
            reply.clear();
            return -1;
        }

        try {
            reply.append(buffer, static_cast<size_t>(count));
        } catch (const std::bad_alloc &) {
            errno = ENOMEM;
            perror("store Directory Server TCP reply");
            reply.clear();
            return -1;
        }

        const size_t newline = reply.find('\n');
        if (newline != std::string::npos) {
            // O protocolo consome uma linha, mesmo se recv leu bytes a mais.
            reply.resize(newline + 1);
            return 0;
        }
    }
}

} // namespace

// Cria o socket usado pelos pedidos UDP ao Directory Server.
int create_udp_socket(void)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        perror("socket UDP");
    return fd;
}

// Converte o IP textual e prepara a estrutura de endereço do servidor.
int make_server_address(struct sockaddr_in *address, const char *ds_ip, int ds_port)
{
    if (!address || !ds_ip || ds_port < 1 || ds_port > 65535) {
        fprintf(stderr, "Invalid Directory Server address or port.\n");
        return -1;
    }

    *address = {};
    address->sin_family = AF_INET;
    address->sin_port = htons(static_cast<uint16_t>(ds_port));
    if (inet_pton(AF_INET, ds_ip, &address->sin_addr) != 1) {
        fprintf(stderr, "Invalid Directory Server IPv4 address: %s\n", ds_ip);
        return -1;
    }
    return 0;
}

// Estabelece a conexão sem bloquear além do limite informado.
int connect_tcp_with_timeout(int fd, const struct sockaddr_in *address,
                             int timeout_ms)
{
    // O socket fica não bloqueante apenas durante connect(); as flags originais são restauradas.
    if (fd < 0 || !address || address->sin_family != AF_INET || timeout_ms <= 0) {
        errno = EINVAL;
        return -1;
    }

    const int original_flags = fcntl(fd, F_GETFL, 0);
    if (original_flags < 0)
        return -1;
    const bool restore_flags = (original_flags & O_NONBLOCK) == 0;
    if (restore_flags && fcntl(fd, F_SETFL, original_flags | O_NONBLOCK) < 0)
        return -1;

    const TcpDeadline deadline = std::chrono::steady_clock::now() +
                                 std::chrono::milliseconds(timeout_ms);
    int result = -1;
    int saved_error = 0;
    const int connected = connect(fd,
                                  reinterpret_cast<const struct sockaddr *>(address),
                                  sizeof(*address));
    // Uma conexão em andamento só é considerada concluída após verificar SO_ERROR.
    if (connected == 0) {
        result = 0;
    } else if (errno == EINPROGRESS || errno == EALREADY || errno == EINTR) {
        if (wait_for_socket(fd, POLLOUT, deadline) < 0) {
            saved_error = errno;
        } else {
            int socket_error = 0;
            socklen_t error_length = sizeof(socket_error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error,
                           &error_length) < 0)
                saved_error = errno;
            else if (socket_error != 0)
                saved_error = socket_error;
            else
                result = 0;
        }
    } else {
        saved_error = errno;
    }

    // Restaura o modo original para não deixar o socket do chamador não bloqueante por acidente.
    if (restore_flags && fcntl(fd, F_SETFL, original_flags) < 0 && result == 0) {
        saved_error = errno;
        result = -1;
    }
    if (result < 0)
        errno = saved_error != 0 ? saved_error : EIO;
    return result;
}

// Coordena uma transação TCP completa com o Directory Server.
int tcp_exchange(const struct sockaddr_in *server, int port,
                 const char *request, std::string &reply)
{
    // Partilha um único prazo entre conexão, envio do pedido e recebimento da resposta.
    reply.clear();
    if (!server || server->sin_family != AF_INET || !request ||
        port < 1 || port > 65535) {
        fprintf(stderr, "Invalid TCP exchange parameters.\n");
        return -1;
    }

    const TcpDeadline deadline = std::chrono::steady_clock::now() +
                                 std::chrono::milliseconds(TCP_CONTROL_TIMEOUT_MS);
    ScopedFd socket_fd(socket(AF_INET, SOCK_STREAM, 0));
    if (socket_fd.get() < 0) {
        perror("socket TCP");
        return -1;
    }

    const int flags = fcntl(socket_fd.get(), F_GETFL, 0);
    if (flags < 0 || fcntl(socket_fd.get(), F_SETFL, flags | O_NONBLOCK) < 0) {
        perror("configure Directory Server TCP socket");
        return -1;
    }

    struct sockaddr_in target = *server;
    target.sin_port = htons(static_cast<uint16_t>(port));
    const int connect_timeout_ms = std::min(remaining_ms(deadline),
                                            TCP_CONNECT_TIMEOUT_MS);
    // A conexão respeita o menor entre o limite próprio e o prazo total da transação.
    if (connect_timeout_ms <= 0) {
        errno = ETIMEDOUT;
        perror("connect to Directory Server");
        return -1;
    }
    if (connect_tcp_with_timeout(socket_fd.get(), &target, connect_timeout_ms) < 0) {
        perror("connect to Directory Server");
        return -1;
    }

    const size_t request_length = std::strlen(request);
    if (write_all_until(socket_fd.get(), request, request_length, deadline) < 0) {
        perror("write to Directory Server");
        return -1;
    }
    // Sinaliza o fim do pedido sem fechar a direção de leitura da resposta.
    if (shutdown(socket_fd.get(), SHUT_WR) < 0) {
        perror("shutdown Directory Server TCP socket");
        return -1;
    }
    return read_tcp_reply(socket_fd.get(), reply, deadline);
}
