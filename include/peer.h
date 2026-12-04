#ifndef PEER_H
#define PEER_H

// Cliente e servidor TCP usados para transferir arquivos entre peers.
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class PeerServer {
public:
    PeerServer() = default;
    PeerServer(const PeerServer &) = delete;
    PeerServer &operator=(const PeerServer &) = delete;
    // Para e junta todas as threads antes de libertar o estado do servidor.
    ~PeerServer();

    // Abre o listener de forma síncrona e inicia a thread do servidor.
    bool start(int port, std::string &error);
    // Interrompe o listener e aguarda o servidor e os workers terminarem.
    void stop();

private:
    struct ClientWorker {
        std::thread thread;
        // Publicado pelo worker antes de terminar e observado pela thread do servidor.
        std::atomic<bool> done{false};
        // Protegido por workers_mutex_ durante shutdown() e close().
        int fd = -1;
    };

    // Thread principal: aceita conexões e coordena o encerramento dos workers.
    void serve();
    // Remove workers concluídos após fazer join das respetivas threads.
    void reap_finished_workers();
    // Regista a conexão ou envia resposta de rejeição se não houver vaga.
    void handle_accepted_client(int client_fd);

    // Serializa start() e stop() para evitar ciclos de vida concorrentes.
    std::mutex lifecycle_mutex_;
    // Protege os descritores contra shutdown() concorrente com close().
    std::mutex workers_mutex_;
    int listen_fd_ = -1;
    // Sinaliza à thread do servidor que deve sair do ciclo de aceitação.
    std::atomic<bool> running_{false};
    std::thread server_thread_;
    // A thread do servidor é a única que altera esta lista.
    std::vector<std::unique_ptr<ClientWorker>> client_workers_;
};

// Baixa um arquivo, confere o tamanho esperado e remove a saída parcial se houver falha.
int download_peer_file(const std::string &peer_ip, int peer_port,
                       const std::string &filename,
                       const std::string &destination,
                       unsigned long long expected_size,
                       std::string &error);

#endif
