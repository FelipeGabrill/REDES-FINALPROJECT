#include "peer.h"

#include "network.h"
#include "protocol.h"
#include "scoped_fd.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <exception>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
    // Máximo de pedidos de peers atendidos ao mesmo tempo (uma thread cada);
    // acima disso a nova ligação recebe "RGT NOK\n" e é fechada.
    constexpr int MAX_PEER_CONNECTIONS = 10;

    // Depois do pedido, um cliente normal não manda mais nada; o servidor descarta no
    // máximo isto à espera de que ele feche, para nenhum cliente o prender para sempre.
    constexpr size_t MAX_DISCARDED_BYTES = 64 * 1024;

    // Ligações em atendimento. Só a thread do accept_loop incrementa, e cada
    // worker decrementa ao terminar; é o único estado partilhado entre as threads
    // do servidor de peers.
    std::atomic<int> active_connections{0};

    // Copia exatamente size bytes de from para to (arquivo -> socket ou socket -> arquivo).
    int copy_bytes(int from, int to, unsigned long long size)
    {
        char buffer[16384];
        while (size > 0) {
            const size_t chunk = size < sizeof(buffer) ? static_cast<size_t>(size)
                                                    : sizeof(buffer);
            if (read_exact(from, buffer, chunk) < 0 || write_all(to, buffer, chunk) < 0)
                return -1;
            size -= chunk;
        }
        return 0;
    }

    // Responde "RGT NOK\n" ou "RGT ERR\n".
    void send_status(int fd, const char *status)
    {
        const std::string reply = std::string("RGT ") + status + "\n";
        write_all(fd, reply.data(), reply.size());
    }

    // Lê e descarta o que o cliente mandar além do pedido, até ele fechar a ligação, a
    // leitura falhar ou chegar a MAX_DISCARDED_BYTES. Com MSG_DONTWAIT, só descarta o
    // que já chegou, sem esperar.
    void discard_input(int fd, int flags)
    {
        char buffer[512];
        size_t total = 0;
        ssize_t count;
        while (total < MAX_DISCARDED_BYTES && (count = recv(fd, buffer, sizeof(buffer), flags)) > 0)
            total += static_cast<size_t>(count);
    }

    // Lê o pedido "GET filename\n" de outro peer e envia a resposta.
    void answer_request(int fd)
    {
        std::string request;
        std::vector<std::string> fields;
        if (read_line(fd, request, 64) == 0)
            fields = split_protocol_line(request);
        // Mensagem inesperada (não é um GET, ou a linha não chegou inteira): só "ERR\n".
        if (fields.empty() || fields[0] != "GET") {
            write_all(fd, "ERR\n", 4);
            return;
        }
        // GET mal formado (campos a mais ou a menos, nome inválido): "RGT ERR\n".
        if (fields.size() != 2 || !valid_filename(fields[1].c_str())) {
            send_status(fd, "ERR");
            return;
        }

        // Só arquivos regulares do diretório atual; O_NOFOLLOW recusa links simbólicos.
        ScopedFd file(open(fields[1].c_str(), O_RDONLY | O_NOFOLLOW));
        struct stat info;
        if (file.get() < 0 || fstat(file.get(), &info) < 0 || !S_ISREG(info.st_mode) ||
            info.st_size > MAX_FILE_SIZE) {
            send_status(fd, "NOK");
            return;
        }

        // "RGT OK Fsize Fdata\n": o tamanho, um espaço, os bytes do arquivo e '\n' no fim.
        const std::string header = "RGT OK " + std::to_string(info.st_size) + " ";
        if (write_all(fd, header.data(), header.size()) == 0 &&
            copy_bytes(file.get(), fd, static_cast<unsigned long long>(info.st_size)) == 0)
            write_all(fd, "\n", 1);
    }

    // Atende uma ligação de outro peer. Pelo protocolo, quem fecha a ligação é o lado que
    // fez o pedido: depois de responder, o servidor só fecha o seu envio (shutdown manda
    // o FIN) e espera o cliente fechar, no máximo 30 s sem dados (o timeout do socket).
    // Fechar com bytes do cliente ainda por ler faria o kernel mandar um RST, que pode
    // apagar a resposta antes de o cliente a ler.
    void serve_connection(int fd)
    {
        ScopedFd client(fd);
        answer_request(fd);
        shutdown(fd, SHUT_WR);
        discard_input(fd, 0);
    }

    // Corpo de cada worker: atende a ligação e libera a vaga no fim.
    void serve_and_release(int fd)
    {
        serve_connection(fd);
        active_connections.fetch_sub(1);
    }

    // Recusa só esta ligação, sem afetar as transferências em curso. A thread do accept
    // não pode ficar à espera do cliente: descarta só o que já chegou (normalmente o GET)
    // antes de fechar, o que evita o RST na maioria dos casos.
    void refuse_connection(int fd)
    {
        send_status(fd, "NOK");
        shutdown(fd, SHUT_WR);
        discard_input(fd, MSG_DONTWAIT);
        close(fd);
    }

    // Aceita ligações para sempre; cada uma é atendida numa thread própria,
    // até MAX_PEER_CONNECTIONS ao mesmo tempo.
    void accept_loop(int listen_fd)
    {
        while (true) {
            const int client_fd = accept(listen_fd, nullptr, nullptr);
            // Uma falha do accept() (sinal, ligação abortada pelo cliente) é passageira:
            // tenta de novo. Com o limite de MAX_PEER_CONNECTIONS, o processo não chega
            // a ficar sem descritores com os limites normais do sistema.
            if (client_fd < 0)
                continue;
            set_timeouts(client_fd, TCP_TIMEOUT_SECONDS);

            if (active_connections.load() >= MAX_PEER_CONNECTIONS) {
                refuse_connection(client_fd);
                continue;
            }
            active_connections.fetch_add(1);
            try {
                std::thread(serve_and_release, client_fd).detach();
            } catch (const std::exception &) {
                // Sem recursos para mais uma thread: devolve a vaga e recusa só esta ligação.
                active_connections.fetch_sub(1);
                refuse_connection(client_fd);
            }
        }
    }
} // namespace

bool start_peer_server(int port, std::string &error)
{
    const int listen_fd = tcp_listen(port, error);
    if (listen_fd < 0)
        return false;
    try {
        // A thread não é esperada: no exit, o processo termina e a encerra junto.
        std::thread(accept_loop, listen_fd).detach();
    } catch (const std::exception &exception) {
        close(listen_fd);
        error = std::string("Could not start peer server thread: ") + exception.what();
        return false;
    }
    return true;
}

int download_peer_file(const std::string &peer_ip, int peer_port,
                       const std::string &filename,
                       const std::string &destination,
                       unsigned long long expected_size,
                       std::string &error)
{
    struct sockaddr_in address;
    if (make_server_address(&address, peer_ip.c_str(), peer_port) < 0) {
        error = "Invalid peer address.";
        return -1;
    }
    ScopedFd socket_fd(tcp_connect(&address));
    const int fd = socket_fd.get();
    if (fd < 0) {
        error = "Could not connect to peer: " + std::generic_category().message(errno);
        return -1;
    }
    const std::string request = "GET " + filename + "\n";
    if (write_all(fd, request.data(), request.size()) < 0) {
        error = "Could not send download request.";
        return -1;
    }

    // Lê "RGT status [Fsize ]" palavra por palavra, sem consumir bytes do arquivo.
    std::string rgt, status, size_text;
    if (read_word(fd, rgt, 3) != ' ' || rgt != "RGT") {
        error = "Peer sent no valid response.";
        return -1;
    }
    const int after_status = read_word(fd, status, 3);
    if (after_status == '\n' && (status == "NOK" || status == "ERR")) {
        error = status == "NOK" ? "Peer does not have that file."
                                : "Peer rejected the request.";
        return -1;
    }
    // Depois do Fsize vem um espaço; um '\n' também é aceito.
    unsigned long long size = 0;
    if (after_status != ' ' || status != "OK" || read_word(fd, size_text, 8) < 0 ||
        !parse_file_size(size_text, size) ||
        size > static_cast<unsigned long long>(MAX_FILE_SIZE)) {
        error = "Peer sent an invalid response or file size.";
        return -1;
    }
    // O tamanho do peer precisa coincidir com o metadado usado para escolher a versão.
    if (size != expected_size) {
        error = "Peer file size does not match the Directory Server.";
        return -1;
    }

    // Grava num temporário e só no fim o renomeia: uma falha não deixa arquivo parcial
    // nem estraga a cópia local, que pode estar sendo enviada a outro peer.
    const std::string temporary = destination + ".tmp";
    ScopedFd file(open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644));
    if (file.get() < 0) {
        error = "Could not create " + temporary + ".";
        return -1;
    }
    if (copy_bytes(fd, file.get(), size) < 0 || file.close() < 0 ||
        std::rename(temporary.c_str(), destination.c_str()) < 0) {
        error = "File transfer was interrupted or could not be saved.";
        unlink(temporary.c_str());
        return -1;
    }
    // Consome o '\n' final, se já chegou; a falta dele não invalida o arquivo.
    char newline;
    recv(fd, &newline, 1, MSG_DONTWAIT);
    return 0;
}
