#include "protocol.h"

#include "console.h"

#include <charconv>
#include <cstring>
#include <sstream>

// Aceita apenas dígitos e limita a porta ao intervalo TCP/UDP válido.
int valid_port(const char *text, int *port)
{
    const char *end = text + std::strlen(text);
    int value = 0;
    const auto result = std::from_chars(text, end, value);
    // from_chars aceita um '-' inicial, mas a faixa 1..65535 recusa qualquer negativo.
    if (result.ec != std::errc{} || result.ptr != end || value < 1 || value > 65535)
        return 0;
    *port = value;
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

std::vector<std::string> split_protocol_line(const std::string &line)
{
    std::istringstream input(line);
    std::vector<std::string> fields;
    for (std::string field; input >> field;)
        fields.push_back(field);
    return fields;
}

bool check_reply(const std::vector<std::string> &fields, const char *prefix,
                 size_t min_fields, size_t max_fields)
{
    if (!fields.empty() && fields[0] == prefix &&
        fields.size() >= min_fields && fields.size() <= max_fields)
        return true;
    say_error("Invalid reply from Directory Server (expected %s ...).\n", prefix);
    return false;
}
