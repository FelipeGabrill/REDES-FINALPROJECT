#include "peer.h"

#include "peer_internal.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <chrono>
#include <cerrno>
#include <exception>
#include <fcntl.h>
#include <netinet/in.h>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

using namespace peer_internal;

namespace {

constexpr size_t MAX_CLIENT_WORKERS = 16;
constexpr int LISTENER_POLL_TIMEOUT_MS = 1000;

// Reenvia enquanto necessário e reinicia o timeout apenas após bytes enviados.
int write_all_with_idle_timeout(int fd, const char *data, size_t length,
                                int idle_timeout_ms)
{
    size_t offset = 0;
    PeerDeadline deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(idle_timeout_ms);
    while (offset < length) {
        if (wait_for_socket(fd, POLLOUT, deadline) < 0)
            return -1;

        const ssize_t sent = send(fd, data + offset, length - offset,
                                  peer_send_flags());
        if (sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (sent <= 0)
            return -1;

        offset += static_cast<size_t>(sent);
        deadline = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(idle_timeout_ms);
    }
    return 0;
}

// Envia uma resposta curta de estado com prazo limitado.
void send_peer_status(int fd, const char *status)
{
    char response[32];
    const int length = std::snprintf(response, sizeof(response), "RGT %s\n", status);
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(response))
        return;

    const PeerDeadline deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(TCP_CONTROL_DEADLINE_MS);
    write_all_until(fd, response, static_cast<size_t>(length), deadline);
}

// Lê e valida o formato GET filename antes de usar o nome no sistema de arquivos.
bool read_get_request(int fd, std::string &filename)
{
    const PeerDeadline deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(TCP_CONTROL_DEADLINE_MS);
    std::string request;
    if (!read_line_until(fd, request, 128, deadline)) {
        send_peer_status(fd, "ERR");
        return false;
    }

    std::vector<std::string> fields;
    // O nome só pode chegar ao sistema de arquivos depois da validação completa do pedido.
    if (!split_protocol_tokens(request, fields) || fields.size() != 2 ||
        fields[0] != "GET" || !valid_filename(fields[1].c_str())) {
        send_peer_status(fd, "ERR");
        return false;
    }
    filename = fields[1];
    return true;
}

// Envia o tamanho validado antes do conteúdo binário.
bool send_file_header(int fd, off_t file_size)
{
    char header[64];
    const int length = std::snprintf(header, sizeof(header), "RGT OK %lld\n",
                                     static_cast<long long>(file_size));
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(header))
        return false;

    const PeerDeadline deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(TCP_CONTROL_DEADLINE_MS);
    return write_all_until(fd, header, static_cast<size_t>(length), deadline) == 0;
}

// Transfere somente os bytes anunciados, em blocos de 16 KB.
void send_file_contents(int socket_fd, int file_fd, off_t file_size)
{
    char buffer[16384];
    off_t remaining = file_size;
    while (remaining > 0) {
        const size_t wanted = remaining < static_cast<off_t>(sizeof(buffer))
                                  ? static_cast<size_t>(remaining)
                                  : sizeof(buffer);
        const ssize_t read_count = read(file_fd, buffer, wanted);
        if (read_count < 0 && errno == EINTR)
            continue;
        // EOF antecipado ou falha de escrita encerra sem anunciar transferência completa.
        if (read_count <= 0 ||
            write_all_with_idle_timeout(socket_fd, buffer,
                                        static_cast<size_t>(read_count),
                                        TCP_IDLE_TIMEOUT_MS) < 0)
            return;
        remaining -= read_count;
    }
}

// Atende uma conexão: valida o pedido, abre o arquivo e responde com RGT.
void serve_connection(int fd)
{
    std::string filename;
    if (!read_get_request(fd, filename))
        return;

    // Evita seguir links simbólicos enviados como nome de arquivo pelo cliente.
    ScopedFd file_fd(open(filename.c_str(), O_RDONLY | O_NOFOLLOW));
    if (file_fd.get() < 0) {
        send_peer_status(fd, "NOK");
        return;
    }

    struct stat info;
    // Só arquivos regulares dentro do limite podem ser anunciados e enviados.
    if (fstat(file_fd.get(), &info) < 0 || !S_ISREG(info.st_mode) ||
        info.st_size < 0 || info.st_size > MAX_FILE_SIZE) {
        send_peer_status(fd, "NOK");
        return;
    }

    if (send_file_header(fd, info.st_size))
        send_file_contents(fd, file_fd.get(), info.st_size);
}

// Prepara o listener não bloqueante que será monitorizado por poll().
int create_peer_listener(int port, std::string &error)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        error = std::string("Could not create peer TCP socket: ") + std::strerror(errno);
        return -1;
    }

    auto fail = [&](const std::string &operation) {
        // Depois de criar o socket, todo erro de configuração fecha o descritor antes de retornar.
        const int socket_error = errno;
        close(fd);
        error = operation + ": " + std::strerror(socket_error);
        return -1;
    };

    int reuse_address = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse_address,
                   sizeof(reuse_address)) < 0)
        return fail("Could not configure peer socket");

    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return fail("Could not configure peer socket");

    struct sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(static_cast<uint16_t>(port));
    if (bind(fd, reinterpret_cast<const struct sockaddr *>(&address),
             sizeof(address)) < 0)
        return fail("Could not bind peer TCP port " + std::to_string(port));
    if (listen(fd, static_cast<int>(MAX_CLIENT_WORKERS)) < 0)
        return fail("Could not listen on peer TCP port");
    return fd;
}

} // namespace

PeerServer::~PeerServer()
{
    // Garante que nenhuma thread permanece ativa após a destruição do objeto.
    stop();
}

bool PeerServer::start(int port, std::string &error)
{
    // A criação síncrona do listener permite devolver erros antes de iniciar a thread.
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    error.clear();
    if (port < 1 || port > 65535) {
        error = "Peer TCP port must be between 1 and 65535.";
        return false;
    }
    if (running_.load()) {
        error = "Peer TCP server is already running.";
        return false;
    }
    // Reaproveita a thread de uma execução anterior antes de iniciar uma nova.
    if (server_thread_.joinable())
        server_thread_.join();

    // Reserva o limite de workers antecipadamente para evitar crescimento durante a aceitação.
    try {
        client_workers_.reserve(MAX_CLIENT_WORKERS);
    } catch (const std::exception &exception) {
        error = std::string("Could not prepare peer workers: ") + exception.what();
        return false;
    }

    const int listener_fd = create_peer_listener(port, error);
    if (listener_fd < 0)
        return false;

    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        listen_fd_ = listener_fd;
        running_.store(true);
    }
    try {
        server_thread_ = std::thread(&PeerServer::serve, this);
    } catch (const std::exception &exception) {
        // Se a thread não iniciar, desfaz o estado publicado e fecha o listener criado.
        std::lock_guard<std::mutex> lock(workers_mutex_);
        running_.store(false);
        listen_fd_ = -1;
        close(listener_fd);
        error = std::string("Could not start peer server: ") + exception.what();
        return false;
    }
    return true;
}

void PeerServer::stop()
{
    // Sinaliza a paragem; serve() interrompe os clientes e aguarda os workers.
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        running_.store(false);
        // Avisa o ciclo de aceitação; serve() mantém a responsabilidade de fechar o listener.
        if (listen_fd_ >= 0)
            shutdown(listen_fd_, SHUT_RDWR);
    }
    if (server_thread_.joinable())
        server_thread_.join();
}

void PeerServer::reap_finished_workers()
{
    // Libera a vaga só após o worker terminar e o join da sua thread.
    for (auto it = client_workers_.begin(); it != client_workers_.end();) {
        if (!(*it)->done.load(std::memory_order_acquire)) {
            ++it;
            continue;
        }
        if ((*it)->thread.joinable())
            (*it)->thread.join();
        it = client_workers_.erase(it);
    }
}

void PeerServer::handle_accepted_client(int client_fd)
{
    // Cada conexão aceita recebe uma thread própria, até ao limite de 16 workers.
    if (!running_.load()) {
        close(client_fd);
        return;
    }
    reap_finished_workers();
    if (client_workers_.size() >= MAX_CLIENT_WORKERS) {
        // Rejeita conexões excedentes para preservar o limite fixo de concorrência.
        send_peer_status(client_fd, "NOK");
        close(client_fd);
        return;
    }

    std::unique_ptr<ClientWorker> worker;
    try {
        worker = std::make_unique<ClientWorker>();
    } catch (const std::exception &) {
        send_peer_status(client_fd, "ERR");
        close(client_fd);
        return;
    }

    worker->fd = client_fd;
    ClientWorker *state = worker.get();
    // Guarda o estado do worker antes de iniciar a thread que mantém o ponteiro para ele.
    client_workers_.push_back(std::move(worker));
    try {
        state->thread = std::thread([this, state, client_fd]() {
            ScopedFd socket_fd(client_fd);
            try {
                serve_connection(client_fd);
            } catch (...) {
                send_peer_status(client_fd, "ERR");
            }

            std::lock_guard<std::mutex> lock(workers_mutex_);
            state->fd = -1;
            socket_fd.close();
            state->done.store(true, std::memory_order_release);
        });
    } catch (const std::exception &) {
        // Sem thread, remove o estado registrado e fecha a conexão aceita neste ciclo.
        client_workers_.pop_back();
        send_peer_status(client_fd, "ERR");
        close(client_fd);
    }
}

void PeerServer::serve()
{
    // Aceita conexões e, ao terminar, interrompe os sockets e aguarda cada worker.
    const int listener_fd = listen_fd_;
    while (running_.load()) {
        // Recolhe threads concluídas antes de decidir se ainda há vagas para novas conexões.
        reap_finished_workers();
        struct pollfd listener = {listener_fd, POLLIN, 0};
        const int ready = poll(&listener, 1, LISTENER_POLL_TIMEOUT_MS);
        // stop() também pode acordar poll; nesse caso, o encerramento é esperado.
        if (!running_.load())
            break;
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0) {
            perror("poll on peer server socket");
            break;
        }
        if (ready == 0)
            continue;
        if (listener.revents & POLLNVAL) {
            errno = EBADF;
            perror("poll on peer server socket");
            break;
        }
        if (!(listener.revents & POLLIN)) {
            if (listener.revents & (POLLERR | POLLHUP))
                std::fprintf(stderr, "Peer listener reported an error.\n");
            break;
        }

        const int client_fd = accept(listener_fd, nullptr, nullptr);
        if (client_fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            if (running_.load())
                perror("accept on peer server socket");
            break;
        }
        handle_accepted_client(client_fd);
    }

    // Ao sair do accept loop, impede novas conexões; o shutdown abaixo interrompe os workers ativos.
    running_.store(false);
    {
        // Interrompe clientes antes do join; o mutex evita corrida com close() dos workers.
        std::lock_guard<std::mutex> lock(workers_mutex_);
        if (listen_fd_ >= 0) {
            close(listen_fd_);
            listen_fd_ = -1;
        }
        for (const auto &worker : client_workers_) {
            // shutdown() liberta workers que estejam bloqueados à espera de dados do cliente.
            if (worker->fd >= 0)
                shutdown(worker->fd, SHUT_RDWR);
        }
    }

    // Aguarda o fim de cada thread antes de destruir os respetivos estados.
    for (const auto &worker : client_workers_) {
        if (worker->thread.joinable())
            worker->thread.join();
    }
    client_workers_.clear();
}
