#include "peer.h"

#include "network.h"
#include "peer_internal.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <chrono>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace peer_internal;

namespace {

constexpr int PEER_CONNECT_TIMEOUT_MS = 10000;

// Grava todos os bytes recebidos, repetindo apenas após escrita parcial ou EINTR.
int write_all(int fd, const char *data, size_t length)
{
    size_t written_total = 0;
    while (written_total < length) {
        const ssize_t written = write(fd, data + written_total, length - written_total);
        if (written < 0 && errno == EINTR)
            continue;
        if (written < 0)
            return -1;
        if (written == 0) {
            errno = EIO;
            return -1;
        }
        written_total += static_cast<size_t>(written);
    }
    return 0;
}

// Aceita somente as respostas RGT definidas pelo protocolo e valida Fsize.
bool read_peer_response_header(int socket_fd, const PeerDeadline &deadline,
                               unsigned long long &file_size, std::string &error)
{
    std::string response;
    if (!read_line_until(socket_fd, response, 64, deadline)) {
        error = "Peer response header was incomplete or timed out.";
        return false;
    }

    std::vector<std::string> fields;
    if (!split_protocol_tokens(response, fields) || fields.size() < 2 ||
        fields[0] != "RGT") {
        error = "Peer sent an invalid response.";
        return false;
    }
    if (fields.size() == 2 && (fields[1] == "NOK" || fields[1] == "ERR")) {
        error = fields[1] == "NOK" ? "Peer does not have that file."
                                    : "Peer rejected the request.";
        return false;
    }
    if (fields[1] != "OK" || fields.size() != 3 ||
        !parse_file_size(fields[2], file_size) ||
        file_size > static_cast<unsigned long long>(MAX_FILE_SIZE)) {
        error = "Peer sent an invalid response or file size.";
        return false;
    }
    return true;
}

// Recebe exatamente Fsize bytes; o prazo reinicia apenas quando recv() progride.
bool receive_file_contents(int socket_fd, int output_fd,
                           unsigned long long file_size, std::string &error)
{
    char buffer[16384];
    unsigned long long remaining = file_size;
    PeerDeadline idle_deadline = std::chrono::steady_clock::now() +
                                 std::chrono::milliseconds(TCP_IDLE_TIMEOUT_MS);

    while (remaining > 0) {
        if (wait_for_socket(socket_fd, POLLIN, idle_deadline) < 0) {
            error = errno == ETIMEDOUT ? "Peer transfer timed out."
                                       : "Could not wait for peer data.";
            return false;
        }

        const size_t wanted = remaining < sizeof(buffer)
                                  ? static_cast<size_t>(remaining)
                                  : sizeof(buffer);
        const ssize_t received = recv(socket_fd, buffer, wanted, MSG_DONTWAIT);
        if (received <= 0) {
            // EINTR/EAGAIN são transitórios; EOF ou outros erros encerram a transferência.
            if (received < 0 &&
                (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            error = received == 0 ? "Peer disconnected before the file was complete."
                                  : "Could not receive peer data.";
            return false;
        }

        // Só atividade real do peer renova o prazo de inatividade.
        idle_deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(TCP_IDLE_TIMEOUT_MS);
        if (write_all(output_fd, buffer, static_cast<size_t>(received)) < 0) {
            error = "Could not write downloaded file.";
            return false;
        }
        remaining -= static_cast<unsigned long long>(received);
    }
    return true;
}

} // namespace

// Coordena GET, valida RGT e grava o conteúdo completo, removendo saída parcial em falha.
int download_peer_file(const std::string &peer_ip, int peer_port,
                       const std::string &filename,
                       const std::string &destination,
                       unsigned long long expected_size,
                       std::string &error)
{
    // O nome já foi validado pelo comando; a resposta do peer continua não confiável.
    struct sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(peer_port));
    if (inet_pton(AF_INET, peer_ip.c_str(), &address.sin_addr) != 1) {
        error = "Invalid peer IPv4 address.";
        return -1;
    }

    ScopedFd socket_fd(socket(AF_INET, SOCK_STREAM, 0));
    if (socket_fd.get() < 0 ||
        connect_tcp_with_timeout(socket_fd.get(), &address,
                                 PEER_CONNECT_TIMEOUT_MS) < 0) {
        error = "Could not connect to peer.";
        return -1;
    }

    const std::string request = "GET " + filename + "\n";
    const PeerDeadline control_deadline = std::chrono::steady_clock::now() +
                                          std::chrono::milliseconds(TCP_CONTROL_DEADLINE_MS);
    if (write_all_until(socket_fd.get(), request.data(), request.size(),
                        control_deadline) < 0) {
        error = "Could not send download request.";
        return -1;
    }

    unsigned long long file_size = 0;
    if (!read_peer_response_header(socket_fd.get(), control_deadline, file_size, error))
        return -1;
    // O tamanho do peer precisa coincidir com o metadado usado para escolher a versão.
    if (file_size != expected_size) {
        error = "Peer file size does not match the Directory Server.";
        return -1;
    }

    // O_EXCL impede sobrescrever um destino criado após a verificação do comando.
    ScopedFd output_fd(open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644));
    if (output_fd.get() < 0) {
        error = "Cannot create destination file.";
        return -1;
    }
    if (!receive_file_contents(socket_fd.get(), output_fd.get(), file_size, error)) {
        output_fd.close();
        // Um arquivo incompleto não pode permanecer visível como download concluído.
        unlink(destination.c_str());
        return -1;
    }
    if (output_fd.close() < 0) {
        error = "Could not finish downloaded file.";
        // Remove o destino também se a falha ocorrer ao fechar o arquivo.
        unlink(destination.c_str());
        return -1;
    }
    return 0;
}
