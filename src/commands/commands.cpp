#include "commands.h"

#include "network.h"
#include "peer.h"
#include "scoped_fd.h"

#include <arpa/inet.h>
#include <algorithm>
#include <errno.h>
#include <fcntl.h>
#include <initializer_list>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

    //É responsável por traduzir o status recebido do Directory Server em uma mensagem compreensível
    void report_resource_status(const char *operation, const char *status)
    {
        if (strcmp(status, "OK") == 0)
            printf("%s successful.\n", operation);
        else if (strcmp(status, "NLG") == 0)
            printf("%s failed: user is not logged in.\n", operation);
        else if (strcmp(status, "UNR") == 0)
            printf("%s failed: user is not registered.\n", operation);
        else if (strcmp(status, "WRP") == 0)
            printf("%s failed: incorrect password.\n", operation);
        else if (strcmp(status, "NOK") == 0)
            printf("%s failed: resource not found or request rejected.\n", operation);
        else if (strcmp(status, "ERR") == 0)
            printf("%s failed: invalid request or parameters.\n", operation);
        else
            printf("%s failed: status %s.\n", operation, status);
    }

    //É específica do login
    void report_login_status(const char *status)
    {
        if (strcmp(status, "OK") == 0)
            printf("Login successful.\n");
        else if (strcmp(status, "NOK") == 0)
            printf("Login failed: incorrect password.\n");
        else if (strcmp(status, "REG") == 0)
            printf("New user registered and logged in successfully.\n");
        else if (strcmp(status, "ERR") == 0)
            printf("Login failed: invalid request or parameters.\n");
        else
            printf("Login failed: status %s.\n", status);
    }

    // Apresenta o resultado da operação de logout
    void report_logout_status(const char *status)
    {
        if (strcmp(status, "OK") == 0)
            printf("Logout successful.\n");
        else if (strcmp(status, "NLG") == 0)
            printf("Logout failed: user is not logged in.\n");
        else if (strcmp(status, "UNR") == 0)
            printf("Logout failed: user is not registered.\n");
        else if (strcmp(status, "WRP") == 0)
            printf("Logout failed: incorrect password.\n");
        else if (strcmp(status, "ERR") == 0)
            printf("Logout failed: invalid request or parameters.\n");
        else
            printf("Logout failed: status %s.\n", status);
    }

    // É específica do unregister.
    void report_unregister_status(const char *status)
    {
        if (strcmp(status, "OK") == 0)
            printf("Unregister successful.\n");
        else if (strcmp(status, "NOK") == 0)
            printf("Unregister failed: user is not logged in.\n");
        else if (strcmp(status, "UNR") == 0)
            printf("Unregister failed: user is not registered.\n");
        else if (strcmp(status, "WRP") == 0)
            printf("Unregister failed: incorrect password.\n");
        else if (strcmp(status, "ERR") == 0)
            printf("Unregister failed: invalid request or parameters.\n");
        else
            printf("Unregister failed: status %s.\n", status);
    }

    // Essa função verifica se o DS devolveu um status permitido para determinada operação.
    bool status_is_allowed(const char *status,
                        std::initializer_list<const char *> allowed_statuses)
    {
        for (const char *allowed : allowed_statuses) {
            if (strcmp(status, allowed) == 0)
                return true;
        }
        return false;
    }

    // Sua responsabilidade é limpar as informações da sessão local.
    void clear_user_session(UserState *user)
    {
        if (user == nullptr)
            return;
        memset(user->uid, 0, sizeof(user->uid));
        memset(user->password, 0, sizeof(user->password));
        user->logged_in = 0;
    }

    // Verifica se o usuário está autenticado antes de executar determinada operação
    bool require_login(const UserState *user)
    {
        if (user != nullptr && user->logged_in)
            return true;
        printf("User is not logged in.\n");
        return false;
    }

    /*1. Envia a requisição usando send_request().
        2. Recebe a resposta do DS.
        3. Faz o parsing usando parse_reply().
        4. Verifica o prefixo da resposta, como RPB.
        5. Confere se o status pertence à lista permitida.
        6. Limpa a sessão local se o DS responder NLG ou UNR.
        7. Apresenta a mensagem ao usuário.
        O parâmetro operation define o texto exibido, enquanto prefix identifica o protocolo de resposta. */ 
    int udp_resource_request(int fd, const struct sockaddr_in *server,
                            UserState *user,
                            const char *request, const char *prefix,
                            const char *operation,
                            std::initializer_list<const char *> allowed_statuses)
    {
        char reply[MAX_MESSAGE];
        char status[16];
        if (send_request(fd, server, request, reply, sizeof(reply)) < 0)
            return -1;
        if (parse_reply(reply, prefix, status, sizeof(status)) < 0)
            return -1;
        if (!status_is_allowed(status, allowed_statuses)) {
            fprintf(stderr, "Unexpected %s status from Directory Server: %s.\n",
                    prefix, status);
            return -1;
        }
        if (user != nullptr &&
            (strcmp(status, "NLG") == 0 || strcmp(status, "UNR") == 0))
            clear_user_session(user);
        report_resource_status(operation, status);
        return 0;
    }

    // interpretar corretamente as respostas do Directory Server.
    bool split_protocol_line(const std::string &message,
                            std::vector<std::string> &tokens)
    {
        // Limpa o vetor anterior
        tokens.clear();

        // Confere o tamanho e o terminador
        if (message.size() < 2 || message.back() != '\n' ||
            message.find('\n') != message.size() - 1)
            return false;

        const size_t content_length = message.size() - 1;
        size_t start = 0;
        for (size_t i = 0; i <= content_length; ++i) {

            // Verifica caracteres permitidos
            if (i < content_length) {
                const unsigned char character = static_cast<unsigned char>(message[i]);
                if (character < ' ' || character > '~')
                    return false;
            }

            // Divide pelos espaços
            if (i != content_length && message[i] != ' ')
                continue;

            // Rejeita campos vazios
            if (i == start)
                return false;
            tokens.emplace_back(message, start, i - start);
            start = i + 1;
        }
        return true;
    }

    // Essa estrutura representa uma versão de determinado arquivo publicada por um usuário.
    struct Version {
        std::string uid;
        std::string label;
        std::string publication_time;
        std::string availability;
        unsigned long long size_bytes = 0;
    };

    // Ela seleciona os candidatos ao download.
    std::vector<Version> select_download_candidates(
        const std::vector<Version> &versions, const char *label)
    {
        std::vector<Version> candidates;
        for (const Version &version : versions) {
            // Excluir versões indisponíveis
            if (version.availability != "AVL")
                continue;

            // Aplicar o filtro de label
            if (label != nullptr && version.label != label)
                continue;
            candidates.push_back(version);
        }

        // Ordenar os candidatos
        // Publicação mais recente primeiro.
        // Em caso de empate, UID menor primeiro.
        std::sort(candidates.begin(), candidates.end(),
                [](const Version &left, const Version &right) {
                    if (left.publication_time != right.publication_time)
                        return left.publication_time > right.publication_time;
                    return left.uid < right.uid;
                });
        return candidates;
    }

    // Esse enum representa três resultados diferentes de uma operação de download.
    enum class DownloadResult { Success, DestinationExists, AllPeersFailed };

    // Essa função tenta baixar o arquivo dos peers encontrados.
    DownloadResult download_from_locations(
        const std::string &filename, const std::vector<PeerEndpoint> &locations,
        PeerEndpoint &successful_peer, std::string &last_error)
    {
        struct stat destination_info;

        // Percorre cada peer disponível.
        for (const PeerEndpoint &endpoint : locations) {

            // Obtém o IP e a porta daquele peer.
            std::string peer_ip = endpoint.ip;

            // Aplica o redirecionamento temporário do UID 123678.
            if (endpoint.uid == "123678")
                peer_ip = "127.0.0.1";

            // Chama download_peer_file()
            if (download_peer_file(peer_ip, endpoint.port, filename, filename,
                                endpoint.expected_size, last_error) == 0) {
                successful_peer = endpoint;
                successful_peer.ip = peer_ip;
                return DownloadResult::Success;
            }

            // Se falhar, tenta o próximo peer.
            if (lstat(filename.c_str(), &destination_info) == 0)
                return DownloadResult::DestinationExists;
        }
        return DownloadResult::AllPeersFailed;
    }

    // Diferencia três situações na consulta ao Directory Server
    enum class VersionsResult { Ok, Empty, Error };

    // Sua responsabilidade é obter as versões de um arquivo no Directory Server, utilizando TCP
    VersionsResult fetch_versions(const struct sockaddr_in *server, int ds_port,
                                const char *filename,
                                std::vector<Version> &versions)
    {
        char request[64];
        std::string reply;

        // Monta a solicitação VRS
        snprintf(request, sizeof(request), "VRS %s\n", filename);
        
        // Estabelece a comunicação TCP com o Directory Server.
        if (tcp_exchange(server, ds_port, request, reply) < 0)
            return VersionsResult::Error;

        std::vector<std::string> fields;
        if (!split_protocol_line(reply, fields) || fields.size() < 2 ||
            fields[0] != "RVR") {
            fprintf(stderr, "Invalid versions reply from Directory Server.\n");
            return VersionsResult::Error;
        }

        const std::string &status = fields[1];
        if (status == "NOK") {
            if (fields.size() != 2) {
                fprintf(stderr, "Unexpected fields in empty versions reply.\n");
                return VersionsResult::Error;
            }
            return VersionsResult::Empty;
        }
        if (status != "OK") {
            fprintf(stderr, "Versions request failed: status %s.\n", status.c_str());
            return VersionsResult::Error;
        }

        if (fields.size() == 2) {
            fprintf(stderr,
                    "Inconsistent versions reply: RVR OK contains no versions.\n");
            return VersionsResult::Error;
        }

        // Cada versão possui exatamente cinco campos depois do prefixo e do status.
        if ((fields.size() - 2) % 5 != 0) {
            fprintf(stderr, "Incomplete version entry from Directory Server.\n");
            return VersionsResult::Error;
        }

        // verificar
        std::set<std::string> unique_uids;
        for (size_t i = 2; i < fields.size(); i += 5) {
            Version version;
            version.uid = fields[i];
            version.label = fields[i + 2];
            version.publication_time = fields[i + 3];
            version.availability = fields[i + 4];
            if (!valid_uid(version.uid.c_str()) ||
                !parse_file_size(fields[i + 1], version.size_bytes) ||
                !valid_label(version.label.c_str()) ||
                (version.availability != "AVL" && version.availability != "NAV") ||
                !unique_uids.insert(version.uid).second) {
                fprintf(stderr, "Invalid version entry from Directory Server.\n");
                return VersionsResult::Error;
            }
            versions.push_back(version);
        }
        return VersionsResult::Ok;
    }

    // Essa função descobre o endereço de um usuário específico.
    int query_location(int fd, const struct sockaddr_in *server,
                    const std::string &filename, const Version &version,
                    std::vector<PeerEndpoint> &locations)
    {
        char request[64];
        char reply[MAX_MESSAGE];
        snprintf(request, sizeof(request), "WHR %s %s\n",
                filename.c_str(), version.uid.c_str());
        if (send_request(fd, server, request, reply, sizeof(reply)) < 0)
            return -1;

        std::vector<std::string> fields;
        if (!split_protocol_line(std::string(reply), fields) || fields.size() < 2 ||
            fields[0] != "RWH") {
            fprintf(stderr, "Invalid location reply from Directory Server.\n");
            return -1;
        }
        if (fields[1] == "NOK") {
            if (fields.size() != 2) {
                fprintf(stderr, "Unexpected fields in unavailable location reply.\n");
                return -1;
            }
            return 0;
        }
        if (fields[1] != "OK") {
            fprintf(stderr, "Location request failed: status %s.\n",
                    fields[1].c_str());
            return -1;
        }

        if (fields.size() < 4 || (fields.size() - 2) % 2 != 0) {
            fprintf(stderr, "RWH OK reply contains an incomplete peer endpoint.\n");
            return -1;
        }

        int endpoint_count = 0;
        for (size_t i = 2; i < fields.size(); i += 2) {
            struct in_addr address;
            int port = 0;

            // Depois valida cada endereço e Valida também cada porta
            if (inet_pton(AF_INET, fields[i].c_str(), &address) != 1 ||
                !valid_port(fields[i + 1].c_str(), &port)) {
                fprintf(stderr, "Invalid peer endpoint in Directory Server reply.\n");
                return -1;
            }

            // Se estiver tudo correto, adiciona à lista
            locations.push_back({version.uid, fields[i], port, version.size_bytes});
            ++endpoint_count;
        }
        return endpoint_count;
    }

    // Essa função executa várias consultas WHR, uma para cada versão AVL
    // Se uma consulta WHR falhar, a operação é interrompida. 
    // Ja no GET O argumento true permite continuar tentando os próximos peers, mesmo que uma consulta WHR falhe.
    int find_locations(int fd, const struct sockaddr_in *server,
                    const std::string &filename,
                    const std::vector<Version> &versions,
                    std::vector<PeerEndpoint> &locations,
                    bool continue_after_lookup_error = false,
                    size_t *lookup_failures = nullptr)
    {
        // verificar
        if (lookup_failures != nullptr)
            *lookup_failures = 0;
        std::set<std::string> unique_endpoints;
        for (const Version &version : versions) {
            if (version.availability != "AVL")
                continue;
            std::vector<PeerEndpoint> found;
            const int result = query_location(fd, server, filename, version, found);
            if (result < 0) {
                if (lookup_failures != nullptr)
                    ++*lookup_failures;
                if (continue_after_lookup_error)
                    continue;
                return -1;
            }
            for (const PeerEndpoint &endpoint : found) {
                const std::string key = endpoint.uid + " " + endpoint.ip + " " +
                                        std::to_string(endpoint.port);
                if (unique_endpoints.insert(key).second)
                    locations.push_back(endpoint);
            }
        }
        return static_cast<int>(locations.size());
    }

} 

// É responsável por autenticar ou registrar um usuário
int command_login(int fd, const struct sockaddr_in *server,
                  UserState *user, const char *uid,
                  const char *password, int peer_port)
{
    if (user == nullptr || !valid_uid(uid)) {
        printf("Invalid UID: exactly 6 decimal digits required.\n");
        return 0;
    }
    if (!valid_password(password)) {
        printf("Invalid password: exactly 8 ASCII letters or digits required.\n");
        return 0;
    }
    if (peer_port < 1 || peer_port > 65535) {
        printf("Invalid peer TCP port.\n");
        return 0;
    }

    char request[MAX_MESSAGE];
    char reply[MAX_MESSAGE];
    char status[16];
    snprintf(request, sizeof(request), "LIN %s %s %d\n", uid, password, peer_port);
    if (send_request(fd, server, request, reply, sizeof(reply)) < 0 ||
        parse_reply(reply, "RLI", status, sizeof(status)) < 0)
        return -1;
    if (!status_is_allowed(status, {"OK", "NOK", "REG", "ERR"})) {
        fprintf(stderr, "Unexpected RLI status from Directory Server: %s.\n", status);
        return -1;
    }

    report_login_status(status);
    if (strcmp(status, "OK") == 0 || strcmp(status, "REG") == 0) {
        snprintf(user->uid, sizeof(user->uid), "%s", uid);
        snprintf(user->password, sizeof(user->password), "%s", password);
        user->logged_in = 1;
    }
    return 0;
}

// É responsável por encerrar a sessão atual
int command_logout(int fd, const struct sockaddr_in *server, UserState *user)
{
    if (!require_login(user))
        return 0;

    char request[MAX_MESSAGE];
    char reply[MAX_MESSAGE];
    char status[16];
    snprintf(request, sizeof(request), "LOU %s %s\n", user->uid, user->password);
    if (send_request(fd, server, request, reply, sizeof(reply)) < 0 ||
        parse_reply(reply, "RLO", status, sizeof(status)) < 0)
        return -1;
    if (!status_is_allowed(status, {"OK", "NLG", "UNR", "WRP", "ERR"})) {
        fprintf(stderr, "Unexpected RLO status from Directory Server: %s.\n", status);
        return -1;
    }

    report_logout_status(status);
    if (strcmp(status, "OK") == 0 || strcmp(status, "NLG") == 0 ||
        strcmp(status, "UNR") == 0)
        clear_user_session(user);
    return 0;
}

// O fluxo é parecido com logout, mas solicita a remoção do registro do usuário.
int command_unregister(int fd, const struct sockaddr_in *server, UserState *user)
{
    if (!require_login(user))
        return 0;

    char request[MAX_MESSAGE];
    char reply[MAX_MESSAGE];
    char status[16];
    snprintf(request, sizeof(request), "UNR %s %s\n", user->uid, user->password);
    if (send_request(fd, server, request, reply, sizeof(reply)) < 0 ||
        parse_reply(reply, "RUR", status, sizeof(status)) < 0)
        return -1;
    if (!status_is_allowed(status, {"OK", "NOK", "UNR", "WRP", "ERR"})) {
        fprintf(stderr, "Unexpected RUR status from Directory Server: %s.\n", status);
        return -1;
    }

    report_unregister_status(status);
    if (strcmp(status, "OK") == 0 || strcmp(status, "NOK") == 0 ||
        strcmp(status, "UNR") == 0)
        clear_user_session(user);
    return 0;
}


int command_publish(int fd, const struct sockaddr_in *server, UserState *user,
                    const char *filename, const char *label)
{
    if (!require_login(user))
        return 0;
    if (!valid_filename(filename)) {
        printf("Invalid filename: use up to 24 ASCII characters with a 3-character extension.\n");
        return 0;
    }
    if (!valid_label(label)) {
        printf("Invalid label: use 1 to 20 ASCII letters, digits, '-' or '_'.\n");
        return 0;
    }

    ScopedFd file_fd(open(filename, O_RDONLY | O_NOFOLLOW));
    if (file_fd.get() < 0) {
        printf("File does not exist in the current directory: %s\n", filename);
        return 0;
    }
    struct stat info;
    if (fstat(file_fd.get(), &info) < 0 || !S_ISREG(info.st_mode)) {
        printf("File does not exist in the current directory: %s\n", filename);
        return 0;
    }
    if (info.st_size < 0 || info.st_size > MAX_FILE_SIZE) {
        printf("File size must be between 0 and 10,000,000 bytes.\n");
        return 0;
    }
    file_fd.close();

    char request[MAX_MESSAGE];
    snprintf(request, sizeof(request), "PUB %s %s %s %lld %s\n",
             user->uid, user->password, filename,
             static_cast<long long>(info.st_size), label);
    return udp_resource_request(fd, server, user, request, "RPB", "Publish",
                                {"OK", "NLG", "UNR", "WRP", "NOK", "ERR"});
}

int command_remove(int fd, const struct sockaddr_in *server, UserState *user,
                   const char *filename)
{
    if (!require_login(user))
        return 0;
    if (!valid_filename(filename)) {
        printf("Invalid filename.\n");
        return 0;
    }

    char request[MAX_MESSAGE];
    snprintf(request, sizeof(request), "REM %s %s %s\n",
             user->uid, user->password, filename);
    return udp_resource_request(fd, server, user, request, "RRM", "Remove",
                                {"OK", "NLG", "UNR", "WRP", "NOK", "ERR"});
}

// listar recursos
int command_list(int fd, const struct sockaddr_in *server)
{
    // Enviar a solicitação
    char reply[MAX_MESSAGE];
    if (send_request(fd, server, "LST\n", reply, sizeof(reply)) < 0)
        return -1;

    // Verifica se a resposta está corretamente formatada e separa os campos.
    std::vector<std::string> fields;
    if (!split_protocol_line(std::string(reply), fields) || fields.size() < 2 ||
        fields[0] != "RLS") {
        fprintf(stderr, "Invalid resource list reply from Directory Server.\n");
        return -1;
    }

    const std::string &status = fields[1];
    if (status != "OK" && status != "NOK") {
        fprintf(stderr, "Unexpected RLS status from Directory Server: %s.\n",
                status.c_str());
        return -1;
    }

    if (status == "NOK") {
        // Uma resposta precisa ter pelo menos dois elementos
        if (fields.size() != 2) {
            fprintf(stderr, "Unexpected fields in empty resource list reply.\n");
            return -1;
        }
        printf("No resources are currently known.\n");
        return 0;
    }

    // Verificar o limite de 50 arquivos
    std::vector<std::string> names;
    std::set<std::string> unique_names;
    if (fields.size() == 2 || fields.size() > 52) {
        fprintf(stderr, "Directory Server returned an invalid filename count.\n");
        return -1;
    }

    // Validar cada filename e detectar duplicidade
    for (size_t i = 2; i < fields.size(); ++i) {
        const std::string &name = fields[i];
        if (!valid_filename(name.c_str())) {
            fprintf(stderr, "Directory Server returned an invalid filename.\n");
            return -1;
        }
        if (!unique_names.insert(name).second) {
            fprintf(stderr, "Directory Server returned a duplicate filename.\n");
            return -1;
        }
        names.push_back(name);
    }

    // Exibir
    printf("Known resources (%zu):\n", names.size());
    for (const std::string &entry : names)
        printf("  %s\n", entry.c_str());
    return 0;
}

// consultar versões
int command_versions(const struct sockaddr_in *server, int ds_port,
                     const char *filename)
{
    // Validar filename
    if (!valid_filename(filename)) {
        printf("Invalid filename.\n");
        return 0;
    }

    // Criar o vetor
    std::vector<Version> versions;

    // Buscar as versões
    const VersionsResult result = fetch_versions(server, ds_port, filename, versions);
    
    // Interpretar o resultado
    if (result == VersionsResult::Error)
        return -1;
    
    // Se houve erro de comunicação ou resposta inválida, a função termina.
    if (result == VersionsResult::Empty) {
        printf("No available versions for %s.\n", filename);
        return 0;
    }

    // Exibir
    printf("Versions of %s:\n", filename);
    if (versions.empty()) {
        printf("  No peer versions were returned.\n");
        return 0;
    }
    for (const Version &entry : versions) {
        printf("  UID %s | %llu bytes | label %s | published %s | %s\n",
               entry.uid.c_str(), entry.size_bytes, entry.label.c_str(),
               entry.publication_time.c_str(),

               // O operador ternário converte o código técnico em uma informação mais fácil de entender
               entry.availability == "AVL" ? "online" : "offline");
    }
    return 0;
}

// Descobrir a localização dos peers
int command_where(int udp_fd, const struct sockaddr_in *server, int ds_port,
                  const char *filename)
{
    // Validar filename
    if (!valid_filename(filename)) {
        printf("Invalid filename.\n");
        return 0;
    }
    
    // Consultar as versões
    std::vector<Version> versions;
    const VersionsResult result = fetch_versions(server, ds_port, filename, versions);
    if (result == VersionsResult::Error)
        return -1;
    
    // Verificar se há versões
    if (result == VersionsResult::Empty || versions.empty()) {
        printf("No available peers for %s.\n", filename);
        return 0;
    }

    // Descobrir as localizações
    // A função percorre as versões e consulta cada usuário que estiver AVL.
    std::vector<PeerEndpoint> locations;
    const int lookup_result = find_locations(udp_fd, server, filename, versions,
                                             locations);
    // Tratar erro
    if (lookup_result < 0)
        return -1;

    // Verificar se encontrou peers
    if (locations.empty()) {
        printf("No peer is currently online and publishing %s.\n", filename);
        return 0;
    }

    // Mostrar os endpoints
    printf("Available peers for %s:\n", filename);
    for (const PeerEndpoint &endpoint : locations)
        printf("  UID %s | %s:%d\n", endpoint.uid.c_str(), endpoint.ip.c_str(),
               endpoint.port);
    return 0;
}

// Selecionar e baixar o arquivo
int command_get(int udp_fd, const struct sockaddr_in *server, int ds_port,
                const char *filename, const char *label)
{
    // Validar filename e label
    if (!valid_filename(filename)) {
        printf("Invalid filename.\n");
        return 0;
    }
    if (label != nullptr && !valid_label(label)) {
        printf("Invalid label: use 1 to 20 ASCII letters, digits, '-' or '_'.\n");
        return 0;
    }

    // Verificar se o destino já existe
    struct stat destination_info;
    if (lstat(filename, &destination_info) == 0) {
        printf("Download failed: destination already exists: %s\n", filename);
        return 0;
    }
    /* e lstat() falhou, o programa verifica por quê.
    - ENOENT: o destino não existe, pode prosseguir.
    - Outro erro: não foi possível verificar o destino com segurança.*/
    if (errno != ENOENT) {
        printf("Download failed: cannot inspect destination %s: %s\n",
               filename, strerror(errno));
        return -1;
    }

    // Consultar as versões
    // A aplicação obtém os metadados dos usuários que publicaram o arquivo.
    std::vector<Version> versions;
    const VersionsResult result = fetch_versions(server, ds_port, filename, versions);
    if (result == VersionsResult::Error)
        return -1;
    if (result == VersionsResult::Empty || versions.empty()) {
        if (label != nullptr)
            printf("No available versions for %s with label %s.\n", filename,
                   label);
        else
            printf("No available versions for %s.\n", filename);
        return 0;
    }

    // Selecionar os candidatos
    std::vector<Version> candidates = select_download_candidates(versions, label);
    if (candidates.empty()) {
        if (label != nullptr)
            printf("No available versions for %s with label %s.\n", filename,
                   label);
        else
            printf("No peer is currently online and publishing %s.\n", filename);
        return 0;
    }

    // Consultar as localizações
    // A aplicação conhece os UIDs, mas ainda precisa dos endereços de rede. Envia WHR para cada candidato.
    std::vector<PeerEndpoint> locations;
    size_t lookup_failures = 0;
    // true: Ele habilita a continuação após erros nas consultas de localização.
    if (find_locations(udp_fd, server, filename, candidates, locations, true,
                       &lookup_failures) < 0)
        return -1;
    if (locations.empty()) {
        if (lookup_failures > 0) {
            printf("Could not locate any eligible peer for %s; one or more location queries failed.\n",
                   filename);
            return -1;
        }
        if (label != nullptr)
            printf("No peer is currently online and publishing %s with label %s.\n",
                   filename, label);
        else
            printf("No peer is currently online and publishing %s.\n", filename);
        return 0;
    }

    //Diferenciar ausência de peers de falhas de localização
    std::string last_error;
    PeerEndpoint successful_peer;

    // Realizar a transferência
    const DownloadResult download_result = download_from_locations(
        filename, locations, successful_peer, last_error);

    // Resultado do download
    if (download_result == DownloadResult::Success) {
        printf("Downloaded %s (%llu bytes) from UID %s at %s:%d.\n",
               filename, successful_peer.expected_size,
               successful_peer.uid.c_str(),
               successful_peer.ip.c_str(), successful_peer.port);
        return 0;
    }
    if (download_result == DownloadResult::DestinationExists) {
        printf("Download failed: destination already exists: %s\n", filename);
        return 0;
    }
    printf("Download failed from all available peers: %s\n", last_error.c_str());
    return -1;
}
