#ifndef PROTOCOL_H
#define PROTOCOL_H

// Limites, validadores e leitura das mensagens do protocolo.
#include <cstdint>
#include <stddef.h>
#include <string>
#include <vector>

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

// Divide uma mensagem nas palavras separadas por espaços (o '\n' final é ignorado).
std::vector<std::string> split_protocol_line(const std::string &line);
// Confere o prefixo e o número de campos de uma resposta do DS (prefixo e status
// incluídos); se a resposta não bater, avisa o usuário e devolve false.
bool check_reply(const std::vector<std::string> &fields, const char *prefix,
                 size_t min_fields, size_t max_fields = SIZE_MAX);

#endif
