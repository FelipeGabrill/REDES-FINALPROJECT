#include "protocol.h"

#include <array>
#include <charconv>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>

// Aceita apenas dígitos e limita a porta ao intervalo TCP/UDP válido.
int valid_port(const char *text, int *port)
{
    if (!text || !port || *text == '\0')
        return 0;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(text); *p; ++p) {
        if (*p < '0' || *p > '9')
            return 0;
    }

    errno = 0;
    char *end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (errno || end == text || *end != '\0' || value < 1 || value > 65535)
        return 0;
    *port = static_cast<int>(value);
    return 1;
}

// Confere se o identificador contém exatamente UID_LEN dígitos.
int valid_uid(const char *uid)
{
    if (!uid || std::strlen(uid) != UID_LEN)
        return 0;
    for (int i = 0; i < UID_LEN; ++i) {
        if (uid[i] < '0' || uid[i] > '9')
            return 0;
    }
    return 1;
}

// Verifica caracteres ASCII sem depender das regras de locale.
static int ascii_alnum(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9');
}

// Confere o comprimento e o conjunto de caracteres da palavra-passe.
int valid_password(const char *password)
{
    if (!password || std::strlen(password) != PASSWORD_LEN)
        return 0;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(password); *p; ++p) {
        if (!ascii_alnum(*p))
            return 0;
    }
    return 1;
}

// Aceita nomes simples com extensão de três caracteres e sem separadores de caminho.
int valid_filename(const char *filename)
{
    if (!filename)
        return 0;
    const size_t length = std::strlen(filename);
    if (length < 5 || length > MAX_FILENAME)
        return 0;

    const size_t dot = length - 4;
    if (filename[dot] != '.')
        return 0;
    for (size_t i = 0; i < length; ++i) {
        if (i == dot)
            continue;
        const unsigned char c = static_cast<unsigned char>(filename[i]);
        if (i > dot ? !ascii_alnum(c)
                    : (!ascii_alnum(c) && c != '-' && c != '_'))
            return 0;
    }
    return 1;
}

// Valida as labels permitidas pelo protocolo.
int valid_label(const char *label)
{
    if (!label)
        return 0;
    const size_t length = std::strlen(label);
    if (length == 0 || length > MAX_LABEL)
        return 0;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(label); *p; ++p) {
        if (!ascii_alnum(*p) && *p != '-' && *p != '_')
            return 0;
    }
    return 1;
}

// Converte o tamanho apenas se todo o campo for numérico e couber no tipo.
int parse_file_size(const std::string &text, unsigned long long &value)
{
    unsigned long long parsed;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
        return 0;
    value = parsed;
    return 1;
}

namespace {

constexpr size_t UDP_REPLY_BUFFER_SIZE = 2048;

// UDP replies are one printable protocol line ending in a single newline.
bool valid_udp_reply(const char *data, size_t length)
{
    if (length == 0 || data[length - 1] != '\n')
        return false;
    for (size_t i = 0; i + 1 < length; ++i) {
        const unsigned char character = static_cast<unsigned char>(data[i]);
        if (character < ' ' || character > '~')
            return false;
    }
    return true;
}

int receive_udp_reply(int fd, const struct sockaddr_in *server,
                      std::string &reply)
{
    // Ignora datagramas de outras origens e mantém um prazo total de recebimento.
    // Define um timeout de 10 segundos
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(10);

    while (true) {
        // Calcula o tempo restante
        const auto now = Clock::now();
        if (now >= deadline) {
            errno = ETIMEDOUT;
            std::fprintf(stderr, "Timed out waiting for a UDP reply from Directory Server.\n");
            return -1;
        }
        
        const int timeout_ms = static_cast<int>(
            std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count());
        // Utiliza poll()
        struct pollfd descriptor = {fd, POLLIN, 0};
        const int ready = poll(&descriptor, 1, timeout_ms);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0) {
            perror("poll for Directory Server UDP reply");
            return -1;
        }
        if (ready == 0)
            continue;
        if (descriptor.revents & POLLNVAL) {
            errno = EBADF;
            perror("poll for Directory Server UDP reply");
            return -1;
        }
        if (!(descriptor.revents & POLLIN)) {
            errno = EIO;
            perror("poll for Directory Server UDP reply");
            return -1;
        }

        std::array<char, UDP_REPLY_BUFFER_SIZE> buffer{};
        struct sockaddr_in from = {};
        struct iovec payload = {buffer.data(), buffer.size()};
        struct msghdr message = {};
        message.msg_name = &from;
        message.msg_namelen = sizeof(from);
        message.msg_iov = &payload;
        message.msg_iovlen = 1;

        // Recebe o datagrama
        const ssize_t received = recvmsg(fd, &message, 0);
        if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (received < 0) {
            perror("recvmsg from Directory Server");
            return -1;
        }
        // Datagramas de outra origem não satisfazem o pedido pendente.
        if (from.sin_family != AF_INET || from.sin_addr.s_addr != server->sin_addr.s_addr ||
            from.sin_port != server->sin_port)
            continue;

        // Não interpreta uma resposta truncada como se fosse uma mensagem completa.
        if ((message.msg_flags & MSG_TRUNC) ||
            received > static_cast<ssize_t>(buffer.size())) {
            errno = EMSGSIZE;
            std::fprintf(stderr, "UDP reply from Directory Server was truncated.\n");
            return -1;
        }
        const size_t reply_size = static_cast<size_t>(received);
        if (!valid_udp_reply(buffer.data(), reply_size)) {
            errno = EPROTO;
            std::fprintf(stderr, "Malformed UDP reply from Directory Server.\n");
            return -1;
        }
        reply.assign(buffer.data(), reply_size);
        return 0;
    }
}

} // namespace

// Enviar pedido UDP ao DS e receber a resposta
int send_request(int fd, const struct sockaddr_in *server,
                 const std::string &request, std::string &reply)
{
    // Envia um datagrama único e aceita somente uma resposta do DS indicado.
    if (fd < 0 || !server || request.empty()) {
        errno = EINVAL;
        return -1;
    }
    reply.clear();

    ssize_t sent;
    do {
        sent = sendto(fd, request.c_str(), request.size(), 0,
                      reinterpret_cast<const struct sockaddr *>(server), sizeof(*server));
    } while (sent < 0 && errno == EINTR);
    if (sent < 0) {
        perror("sendto");
        return -1;
    }
    if (static_cast<size_t>(sent) != request.size()) {
        // UDP envia datagramas atomicamente; um envio parcial não é um pedido válido.
        std::fprintf(stderr, "Incomplete UDP request sent to Directory Server.\n");
        return -1;
    }
    return receive_udp_reply(fd, server, reply);
}

// Validar a resposta e extrair o status
int parse_reply(const std::string &reply, const char *expected_prefix,
                std::string &status)
{
    // Extrai o texto entre o prefixo esperado e o terminador da resposta.
    if (!expected_prefix)
        return -1;

    const size_t prefix_length = std::strlen(expected_prefix);
    if (reply.compare(0, prefix_length, expected_prefix) != 0 ||
        reply.size() <= prefix_length || reply[prefix_length] != ' ')
        return -1;

    const size_t status_start = prefix_length + 1;
    const size_t newline = reply.find('\n', status_start);
    if (newline == std::string::npos || newline != reply.size() - 1 ||
        newline == status_start || reply.find(' ', status_start) < newline)
        return -1;

    status.assign(reply, status_start, newline - status_start);
    return 0;
}
