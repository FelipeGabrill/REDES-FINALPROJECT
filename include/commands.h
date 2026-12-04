#ifndef COMMANDS_H
#define COMMANDS_H

#include "user.h"

#include <netinet/in.h>
#include <string>
#include <vector>

// Autentica o usuário e guarda as credenciais se o servidor aceitar.
int command_login(int fd, const struct sockaddr_in *server,
                  UserState *user, const char *uid,
                  const char *password, int peer_port);
// Encerra a sessão local de acordo com o estado devolvido pelo servidor.
int command_logout(int fd, const struct sockaddr_in *server, UserState *user);
// Remove a conta autenticada e limpa a sessão quando aplicável.
int command_unregister(int fd, const struct sockaddr_in *server, UserState *user);
// Publica no servidor os metadados do arquivo e a sua label.
int command_publish(int fd, const struct sockaddr_in *server, UserState *user,
                    const char *filename, const char *label);
// Remove a publicação do arquivo no Directory Server.
int command_remove(int fd, const struct sockaddr_in *server, UserState *user,
                   const char *filename);
// Lista os recursos conhecidos pelo Directory Server.
int command_list(int fd, const struct sockaddr_in *server);
// Consulta as versões publicadas de um arquivo.
int command_versions(const struct sockaddr_in *server, const char *filename);
// Localiza peers que anunciam versões disponíveis do arquivo.
int command_where(int udp_fd, const struct sockaddr_in *server,
                  const char *filename);
// Começa o download de filename numa thread própria e volta logo ao prompt; o
// resultado aparece no terminal quando ele terminar.
int command_get(const struct sockaddr_in *server, const char *filename,
                const char *label = nullptr);
// Arquivos cujo download em segundo plano ainda não terminou.
std::vector<std::string> downloads_in_progress();
// Espera até todos os downloads em segundo plano terminarem.
void wait_for_downloads();

#endif
