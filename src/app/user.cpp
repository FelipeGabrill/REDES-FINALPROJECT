#include "user.h"

#include "commands.h"
#include "console.h"
#include "network.h"
#include "peer.h"
#include "scoped_fd.h"

#include <signal.h>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

// Encaminha os comandos do terminal para as operações da aplicação.
namespace {

    constexpr const char *DEFAULT_DS_IP = "193.136.138.142";
    constexpr int DEFAULT_DS_PORT = 59000;

    // Mostra a sintaxe esperada quando a configuração de inicialização é inválida.
    void usage(const char *program)
    {
        std::cerr << "Usage: " << program << " -m peerport [-n DSIP] [-p DSport]\n";
    }

    // Apresenta os comandos disponíveis na interface interativa.
    void print_help()
    {
        std::cout << "Commands:\n"
                << "  login UID password\n"
                << "  publish filename label\n"
                << "  remove filename\n"
                << "  list\n"
                << "  versions filename\n"
                << "  where filename\n"
                << "  get filename [label]\n"
                << "  logout | unregister | help | exit\n"
                << "Files are read from and saved to the current directory.\n"
                << "Downloads run in the background; a message shows when each one ends.\n";
    }

    bool execute_user_command(const std::vector<std::string> &args,
                            int udp_fd, const struct sockaddr_in &server,
                            UserState &user, int peer_port)
    {
        // Confere a quantidade de argumentos; cada operação valida os seus valores.
        if (args.empty())
            return true;

        const std::string &command = args[0];
        const size_t count = args.size();
        if (command == "help") {
            if (count == 1) print_help();
            else std::cout << "Usage: help\n";
        } else if (command == "login") {
            if (count != 3) std::cout << "Usage: login UID password\n";
            else if (user.logged_in) std::cout << "A user is already logged in. Logout first.\n";
            else command_login(udp_fd, &server, &user, args[1].c_str(), args[2].c_str(), peer_port);
        } else if (command == "logout") {
            if (count == 1) command_logout(udp_fd, &server, &user);
            else std::cout << "Usage: logout\n";
        } else if (command == "unregister") {
            if (count == 1) command_unregister(udp_fd, &server, &user);
            else std::cout << "Usage: unregister\n";
        } else if (command == "publish") {
            if (count == 3) command_publish(udp_fd, &server, &user, args[1].c_str(), args[2].c_str());
            else std::cout << "Usage: publish filename label\n";
        } else if (command == "remove") {
            if (count == 2) command_remove(udp_fd, &server, &user, args[1].c_str());
            else std::cout << "Usage: remove filename\n";
        } else if (command == "list") {
            if (count == 1) command_list(udp_fd, &server);
            else std::cout << "Usage: list\n";
        } else if (command == "versions") {
            if (count == 2) command_versions(&server, args[1].c_str());
            else std::cout << "Usage: versions filename\n";
        } else if (command == "where") {
            if (count == 2) command_where(udp_fd, &server, args[1].c_str());
            else std::cout << "Usage: where filename\n";
        } else if (command == "get") {
            if (count == 2 || count == 3)
                command_get(&server, args[1].c_str(), count == 3 ? args[2].c_str() : nullptr);
            else
                std::cout << "Usage: get filename [label]\n";
        } else if (command == "exit") {
            // A saída exige logout, para não deixar a sessão ativa no Directory Server, e
            // o fim dos downloads, para nenhum ficar pela metade.
            if (count != 1) {
                std::cout << "Usage: exit\n";
            } else if (user.logged_in) {
                std::cout << "Please execute logout before exit.\n";
            } else if (const auto running = downloads_in_progress(); !running.empty()) {
                std::cout << "Downloads still in progress:";
                for (const std::string &filename : running)
                    std::cout << ' ' << filename;
                std::cout << ". Wait for them to finish before exit.\n";
            } else {
                return false;
            }
        } else {
            std::cout << "Unknown command. Type 'help' to see the available commands.\n";
        }
        return true;
    }

    void run_user_interface(int udp_fd, const struct sockaddr_in &server,
                            UserState &user, int peer_port)
    {
        // Mantém a sessão interativa até ao comando de saída ou ao fim da entrada.
        print_help();
        std::string line;

        while (true) {
            console_prompt();
            const bool have_line = static_cast<bool>(std::getline(std::cin, line));
            console_busy();
            if (!have_line) {
                std::cout << '\n';
                // EOF também encerra a interface: espera pelos downloads em curso e tenta
                // limpar no servidor qualquer sessão local ativa.
                if (const size_t running = downloads_in_progress().size(); running > 0) {
                    std::cout << "Input closed; waiting for " << running
                            << " download(s) to finish.\n" << std::flush;
                    wait_for_downloads();
                    console_flush();
                }
                if (user.logged_in) {
                    std::cout << "Input closed; attempting to log out the active user.\n";
                    command_logout(udp_fd, &server, &user);
                    if (user.logged_in)
                        std::cerr << "Logout could not be confirmed; the Directory Server may still consider this user active.\n";
                }
                return;
            }

            std::istringstream input(line);
            std::vector<std::string> args;
            for (std::string word; input >> word;)
                args.push_back(word);
            if (!execute_user_command(args, udp_fd, server, user, peer_port)) {
                console_flush();  // avisos de downloads que terminaram durante o exit
                return;
            }
        }
    }
} // namespace

int main(int argc, char *argv[])
{
    // Lê a configuração, prepara a rede e inicia o servidor peer.
    const char *ds_ip = DEFAULT_DS_IP;
    int ds_port = DEFAULT_DS_PORT;
    int peer_port = -1;

    for (int option; (option = getopt(argc, argv, "m:n:p:")) != -1;) {
        if (option == 'm') {
            if (!valid_port(optarg, &peer_port)) {
                std::cerr << "Invalid peer port: " << optarg << '\n';
                return 1;
            }
        } else if (option == 'n') {
            ds_ip = optarg;
        } else if (option == 'p') {
            if (!valid_port(optarg, &ds_port)) {
                std::cerr << "Invalid Directory Server port: " << optarg << '\n';
                return 1;
            }
        } else {
            usage(argv[0]);
            return 1;
        }
    }
    if (optind != argc) {
        usage(argv[0]);
        return 1;
    }
    if (peer_port < 1) {
        std::cerr << "Error: -m peerport is mandatory.\n";
        usage(argv[0]);
        return 1;
    }

    // Impede que uma escrita TCP para um peer desconectado encerre o processo.
    signal(SIGPIPE, SIG_IGN);

    // Cria uma estrutura para guardar o endereço IPv4 e a porta do DS
    struct sockaddr_in server {};
    if (make_server_address(&server, ds_ip, ds_port) < 0) {
        std::cerr << "Invalid Directory Server IPv4 address: " << ds_ip << '\n';
        return 1;
    }
    
    // Assume a responsabilidade pelo descritor
    // não precisas de chamar close() manualmente em todos os caminhos de saída da função main()
    ScopedFd udp_socket(create_udp_socket());
    if (udp_socket.get() < 0)
        return 1;

    // O servidor de peers fica ativo, numa thread própria, até o programa terminar.
    std::string peer_error;
    if (!start_peer_server(peer_port, peer_error)) {
        std::cerr << "Peer server startup failed: " << peer_error << '\n';
        return 1;
    }

    std::cout << "NetBoX User (C++17)\n"
              << "Directory Server: " << ds_ip << ':' << ds_port << " (UDP and TCP)\n"
              << "Peer TCP server listening on port " << peer_port << "\n";

    // Cria um estado inicial do utilizador e inicia a interface
    UserState user{};
    run_user_interface(udp_socket.get(), server, user, peer_port);
    return 0;
}
