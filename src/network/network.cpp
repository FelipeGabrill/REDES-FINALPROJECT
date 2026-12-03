#include "network.h"
#include "scoped_fd.h"

#include <arpa/inet.h>
#include <chrono>
#include <errno.h>
#include <exception>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace {

    // Define o prazo geral de uma operacao de controle TCP: 30s
    constexpr int TCP_CONTROL_TIMEOUT_MS = 30000;

    // Define um limite especifico de 10s para estabelecer a conexao TCP
    constexpr int TCP_CONNECT_TIMEOUT_MS = 10000;

    // Define o maximo permitido para uma resposta TCP recebida do DS: 1MiB
    constexpr size_t MAX_TCP_REPLY_BYTES = 1024 * 1024;

    // É um apelido para representar um instante limite no tempo.
    using TcpDeadline = std::chrono::steady_clock::time_point;

    // Calcular o tempo restante
    int remaining_ms(const TcpDeadline &deadline)
    {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            errno = ETIMEDOUT;
            return 0;
        }

        // ceil: arredendo para baixo, exemplo 1,5 milissegundos = 1 milisegundo
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
        return static_cast<int>(remaining.count());
    }

    // Espera o socket ficar disponivel
    int wait_for_socket(int fd, bool wait_for_read, const TcpDeadline &deadline)
    {
        // Um descritor negativo não representa um socket válido.
        if (fd < 0) {
            errno = EBADF;
            return -1;
        }

        // Esse limite é importante porque o select() utiliza conjuntos de descritores com tamanho máximo definido por FD_SETSIZE
        if (fd >= FD_SETSIZE) {
            errno = EINVAL;
            return -1;
        }

        while (true) {

            // calcula o tempo restante
            const int timeout_ms = remaining_ms(deadline);
            if (timeout_ms == 0)
                return -1;

            // prepara o conjunto de descritores
            fd_set descriptors;

            // Limpa o conjunto
            FD_ZERO(&descriptors);

            // Adiciona o socket ao conjunto
            FD_SET(fd, &descriptors);

            // O programa precisa transformar os milissegundos em segundos e microssegundos
            struct timeval timeout = {
                timeout_ms / 1000,
                (timeout_ms % 1000) * 1000
            };

            // Quando wait_for_read é verdadeiro, o socket vai para o conjunto de leitura
            const int ready = select(fd + 1,
                                    wait_for_read ? &descriptors : nullptr,
                                    wait_for_read ? nullptr : &descriptors,
                                    nullptr, &timeout);
            // EINTR significa que a operação foi interrompida por um sinal.
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready < 0)
                return -1;
            
            // Se o tempo acabar, retorna timeout
            if (ready == 0) {
                errno = ETIMEDOUT;
                return -1;
            }

            // Significa que o socket está pronto para a operação monitorada
            if (FD_ISSET(fd, &descriptors))
                return 0;
        }
    }

    // flags de envio
    int send_flags(void)
    {
        return MSG_DONTWAIT;
    }

    int write_all_until(int fd, const char *data, size_t length,
                        const TcpDeadline &deadline)
    {
        size_t offset = 0;
        while (offset < length) {
            if (wait_for_socket(fd, false, deadline) < 0)
                return -1;
            const ssize_t written = send(fd, data + offset, length - offset,
                                        send_flags());
            // São situações que permitem tentar novamente.
            if (written < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            if (written < 0)
                return -1;
            if (written == 0) {
                errno = EPIPE;
                return -1;
            }
            offset += static_cast<size_t>(written);
        }
        return 0;
    }

    // tirar
    bool validate_tcp_request(const char *request, size_t request_length)
    {
        const char *request_newline = static_cast<const char *>(
            memchr(request, '\n', request_length));
        if (request_length == 0 ||
            request_newline != request + request_length - 1) {
            fprintf(stderr, "TCP request must be a single newline-terminated message.\n");
            return false;
        }
        for (size_t i = 0; i + 1 < request_length; ++i) {
            const unsigned char character = static_cast<unsigned char>(request[i]);
            if (character < ' ' || character > '~') {
                fprintf(stderr, "TCP request contains an invalid character.\n");
                return false;
            }
        }
        return true;
    }

    // receber a resposta completa
    int read_tcp_reply(int fd, std::string &reply, const TcpDeadline &deadline)
    {
        // indica se o newline já foi encontrado.
        bool terminated = false;

        // espaço temporário para receber os dados.
        char buffer[4096];

        // Esperar dados
        while (!terminated) {
            if (wait_for_socket(fd, true, deadline) < 0) {
                perror("read from Directory Server");
                reply.clear();
                return -1;
            }

            // Receber os bytes
            const ssize_t received = recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
            if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            if (received < 0) {
                perror("read from Directory Server");
                reply.clear();
                return -1;
            }

            // Detectar encerramento da conexão
            if (received == 0)
                break;

            // limite de memoria (tirar)
            const size_t received_size = static_cast<size_t>(received);
            if (received_size > MAX_TCP_REPLY_BYTES - reply.size()) {
                fprintf(stderr, "Directory Server TCP reply exceeds the 1 MiB limit.\n");
                reply.clear();
                return -1;
            }

            // validacao se encontrou o /n no final (possivel retirar)
            const char *newline = static_cast<const char *>(
                memchr(buffer, '\n', received_size));
            if (newline != nullptr && newline != buffer + received - 1) {
                fprintf(stderr, "Directory Server sent data outside the TCP reply line.\n");
                reply.clear();
                return -1;
            }

            // validar os caracteres (possivel retirar)
            for (size_t i = 0; i < received_size; ++i) {
                const unsigned char character = static_cast<unsigned char>(buffer[i]);
                if (character != '\n' && (character < ' ' || character > '~')) {
                    fprintf(stderr, "Directory Server sent a non-text TCP reply.\n");
                    reply.clear();
                    return -1;
                }
            }

            //Acumular a resposta
            try {
                reply.append(buffer, received_size);
            } catch (const std::exception &) {
                fprintf(stderr, "Could not store Directory Server TCP reply.\n");
                reply.clear();
                return -1;
            }

            // Marcar a mensagem como completa
            terminated = newline != nullptr;
        }

        // Verificações finais
        if (reply.empty()) {
            fprintf(stderr, "Empty reply from Directory Server.\n");
            return -1;
        }

        // Se a conexão foi encerrada sem receber o newline, a resposta está incompleta.
        if (!terminated) {
            fprintf(stderr, "Incomplete TCP reply from Directory Server.\n");
            reply.clear();
            return -1;
        }

        // Se a conexão foi encerrada sem receber o newline, a resposta está incompleta
        if (reply.size() < 2 || reply.back() != '\n' ||
            reply.find('\n') != reply.size() - 1) {
            fprintf(stderr, "Directory Server sent data outside the TCP reply line.\n");
            reply.clear();
            return -1;
        }
        return 0;
    }
} 

// criar socket UDP
int create_udp_socket(void)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("socket UDP");
        return -1;
    }

    return fd;
}

// preparar endereço do DS
int make_server_address(struct sockaddr_in *address, const char *ds_ip, int ds_port)
{
    // Validar os parâmetros
    if (address == nullptr || ds_ip == nullptr || ds_port < 1 || ds_port > 65535) {
        fprintf(stderr, "Invalid Directory Server address or port.\n");
        return -1;
    }

    // Limpar a estrutura
    memset(address, 0, sizeof(*address));

    // Converter a porta
    address->sin_family = AF_INET;
    address->sin_port = htons(static_cast<uint16_t>(ds_port));

    // Converter o IP
    if (inet_pton(AF_INET, ds_ip, &address->sin_addr) != 1) {
        fprintf(stderr, "Invalid Directory Server IPv4 address: %s\n", ds_ip);
        return -1;
    }
    return 0;
}


// conectar utilizando timeout
int connect_tcp_with_timeout(int fd, const struct sockaddr_in *address,
                             int timeout_ms)
{
    // Validar os parâmetros
    if (fd < 0 || address == nullptr || address->sin_family != AF_INET ||
        timeout_ms <= 0) {
        errno = EINVAL;
        return -1;
    }

    // Consultar as flags atuais
    const int original_flags = fcntl(fd, F_GETFL, 0);
    if (original_flags < 0)
        return -1;
    
    // Essas flags controlam características como o modo de operação.
    // Ativar modo não bloqueante
    if (fcntl(fd, F_SETFL, original_flags | O_NONBLOCK) < 0)
        return -1;

    int result = -1;
    int saved_error = 0;

    // Executar connect
    const int connected = connect(fd,
                                  reinterpret_cast<const struct sockaddr *>(address),
                                  sizeof(*address));
    if (connected == 0) {
        // conexão estabelecida imediatamente
        result = 0;
    } else {
        // conexão ainda está sendo estabelecida
        const int connect_error = errno;
        // verificar 
        if (connect_error == EINPROGRESS || connect_error == EALREADY ||
            connect_error == EINTR) {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(timeout_ms);
            if (wait_for_socket(fd, false, deadline) < 0) {
                saved_error = errno;
            } else {
                int socket_error = 0;
                socklen_t error_length = sizeof(socket_error);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error,
                               &error_length) < 0) {
                    saved_error = errno;
                } else if (socket_error != 0) {
                    saved_error = socket_error;
                } else {
                    result = 0;
                }
            }
        } else {
            saved_error = connect_error;
        }
    }

    // Restaurar as flags originais
    if (fcntl(fd, F_SETFL, original_flags) < 0 && result == 0) {
        result = -1;
        saved_error = errno;
    }

    // Retornar o resultado
    if (result < 0)
        errno = saved_error != 0 ? saved_error : EIO;
    return result;
}

// Essa função configura um timeout de recepção no socket.
int set_tcp_receive_timeout(int fd, int timeout_seconds)
{
    if (fd < 0 || timeout_seconds <= 0) {
        errno = EINVAL;
        return -1;
    }

    const struct timeval timeout = {timeout_seconds, 0};
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
}


// coordenar toda a comunicação TCP com o DS
int tcp_exchange(const struct sockaddr_in *server, int port,
                 const char *request, std::string &reply)
{
    // Limpar a resposta anterior
    reply.clear();

    // Validar os parametros
    if (server == nullptr || server->sin_family != AF_INET || request == nullptr ||
        port < 1 || port > 65535) {
        fprintf(stderr, "Invalid TCP exchange parameters.\n");
        return -1;
    }

    // Validar a solicitacao 
    const size_t request_length = strlen(request);
    if (!validate_tcp_request(request, request_length))
        return -1;

    // Criar o deadline geral 
    const TcpDeadline deadline = std::chrono::steady_clock::now() +
                                 std::chrono::milliseconds(TCP_CONTROL_TIMEOUT_MS);

    // Criar o socket TCp
    ScopedFd socket_fd(socket(AF_INET, SOCK_STREAM, 0));
    if (socket_fd.get() < 0) {
        perror("socket TCP");
        return -1;
    }
 
    // Preparar o endereco de destino
    struct sockaddr_in target = *server;
    target.sin_port = htons(static_cast<uint16_t>(port));
    int connect_timeout_ms = remaining_ms(deadline);

    // Calcular o TimeOut de conexao
    if (connect_timeout_ms > TCP_CONNECT_TIMEOUT_MS)
        connect_timeout_ms = TCP_CONNECT_TIMEOUT_MS;
    if (connect_timeout_ms <= 0) {
        errno = ETIMEDOUT;
        perror("connect to Directory Server");
        return -1;
    }

    // Conectar 
    if (connect_tcp_with_timeout(socket_fd.get(), &target, connect_timeout_ms) < 0) {
        perror("connect to Directory Server");
        return -1;
    }

    // Enviar a requisicao
    if (write_all_until(socket_fd.get(), request, request_length, deadline) < 0) {
        perror("write to Directory Server");
        return -1;
    }
    
    // encerrar apenas o lado de escrita
    if (shutdown(socket_fd.get(), SHUT_WR) < 0) {
        perror("shutdown Directory Server TCP socket");
        return -1;
    }

    // Receber a resposta
    return read_tcp_reply(socket_fd.get(), reply, deadline);
}
