#ifndef PROTOCOL_H
#define PROTOCOL_H

// Limites e validadores comuns aos comandos e aos módulos de rede.
#include <netinet/in.h>
#include <stddef.h>
#include <string>

#define UID_LEN 6
#define PASSWORD_LEN 8
#define MAX_FILENAME 24
#define MAX_LABEL 20
#define MAX_FILE_SIZE 10000000

// Validam campos textuais definidos pelo protocolo da aplicação.
int valid_port(const char *s, int *port);
int valid_uid(const char *uid);
int valid_password(const char *password);
int valid_filename(const char *filename);
int valid_label(const char *label);
int parse_file_size(const std::string &text, unsigned long long &value);

// Envia um pedido UDP e recebe a resposta num objeto dimensionado pelo conteúdo.
int send_request(int fd, const struct sockaddr_in *server,
                 const std::string &request, std::string &reply);
// Extrai o estado após confirmar o prefixo da resposta.
int parse_reply(const std::string &reply, const char *expected_prefix,
                std::string &status);

#endif
