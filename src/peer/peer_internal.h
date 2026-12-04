#ifndef PEER_INTERNAL_H
#define PEER_INTERNAL_H

#include "scoped_fd.h"
#include <chrono>
#include <errno.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <vector>

namespace peer_internal {

// Limites usados pelo protocolo TCP peer para controle e inatividade.
constexpr int TCP_CONTROL_DEADLINE_MS = 30000;
constexpr int TCP_IDLE_TIMEOUT_SECONDS = 30;
constexpr int TCP_IDLE_TIMEOUT_MS = TCP_IDLE_TIMEOUT_SECONDS * 1000;

using PeerDeadline = std::chrono::steady_clock::time_point;

// Converte o prazo absoluto em milissegundos para poll().
inline int remaining_ms(const PeerDeadline &deadline)
{
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
        errno = ETIMEDOUT;
        return 0;
    }
    // Arredonda para cima para não transformar um prazo ainda positivo em timeout imediato.
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
    return static_cast<int>(remaining.count());
}

// Aguarda atividade no socket sem ultrapassar o prazo fornecido.
inline int wait_for_socket(int fd, short events, const PeerDeadline &deadline)
{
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
        // POLLERR/POLLHUP são entregues ao próximo send/recv para obter o erro específico.
        return 0;
    }
}

// Evita que send() bloqueie entre poll() e a operação de escrita.
inline int peer_send_flags(void)
{
    return MSG_DONTWAIT;
}

// Envia a mensagem de controle completa dentro de um prazo absoluto.
inline int write_all_until(int fd, const char *data, size_t length,
                    const PeerDeadline &deadline)
{
    size_t offset = 0;
    while (offset < length) {
        if (wait_for_socket(fd, POLLOUT, deadline) < 0)
            return -1;
        const ssize_t written = send(fd, data + offset, length - offset,
                                     peer_send_flags());
        if (written < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (written <= 0)
            return -1;
        // Avança apenas pelos bytes confirmados; send() pode completar só parte da mensagem.
        offset += static_cast<size_t>(written);
    }
    return 0;
}

// Divide campos do peer e rejeita espaços repetidos e caracteres de controle.
inline bool split_protocol_tokens(const std::string &line,
                           std::vector<std::string> &tokens)
{
    tokens.clear();
    if (line.empty())
        return false;

    size_t start = 0;
    for (size_t i = 0; i <= line.size(); ++i) {
        if (i < line.size()) {
            const unsigned char character = static_cast<unsigned char>(line[i]);
            if (character < ' ' || character > '~')
                return false;
        }
        if (i != line.size() && line[i] != ' ')
            continue;
        // Campos vazios indicam espaços duplicados ou no início da mensagem.
        if (i == start)
            return false;
        tokens.emplace_back(line, start, i - start);
        start = i + 1;
    }
    return true;
}

// Lê uma linha limitada, byte a byte, até nova linha, desconexão ou timeout.
inline bool read_line_until(int fd, std::string &line, size_t max_length,
                     const PeerDeadline &deadline)
{
    line.clear();
    // Se atingir max_length sem newline, a linha é recusada em vez de truncada.
    while (line.size() < max_length) {
        char byte = '\0';
        if (wait_for_socket(fd, POLLIN, deadline) < 0)
            return false;
        const ssize_t received = recv(fd, &byte, 1, MSG_DONTWAIT);
        if (received < 0 &&
            (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (received <= 0)
            return false;
        if (byte == '\n')
            return true;
        // CR, NUL e controles C0 invalidam a linha antes do parser de tokens.
        if (byte == '\r' || byte == '\0' ||
            static_cast<unsigned char>(byte) < static_cast<unsigned char>(' '))
            return false;
        line.push_back(byte);
    }
    return false;
}

} // namespace peer_internal

#endif
