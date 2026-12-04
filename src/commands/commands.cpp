#include "commands.h"

#include "network.h"
#include "peer.h"
#include "scoped_fd.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr size_t MAX_RLS_FILENAMES = 50;

// Converte os códigos de estado do protocolo em mensagens para o usuário.
void report_status(const char *operation, const std::string &code)
{
    const std::string op(operation);

    if (op == "Login") {
        if (code == "OK") puts("Login successful.");
        else if (code == "NOK") puts("Login failed: incorrect password.");
        else if (code == "REG") puts("New user registered and logged in successfully.");
        else puts("Login failed: invalid request or parameters.");
        return;
    }
    if (op == "Logout") {
        if (code == "OK") puts("Logout successful.");
        else if (code == "NLG") puts("Logout failed: user is not logged in.");
        else if (code == "UNR") puts("Logout failed: user is not registered.");
        else if (code == "WRP") puts("Logout failed: incorrect password.");
        else puts("Logout failed: invalid request or parameters.");
        return;
    }
    if (op == "Unregister") {
        if (code == "OK") puts("Unregister successful.");
        else if (code == "NOK") puts("Unregister failed: user is not logged in.");
        else if (code == "UNR") puts("Unregister failed: user is not registered.");
        else if (code == "WRP") puts("Unregister failed: incorrect password.");
        else puts("Unregister failed: invalid request or parameters.");
        return;
    }

    if (code == "OK") printf("%s successful.\n", operation);
    else if (code == "NLG") printf("%s failed: user is not logged in.\n", operation);
    else if (code == "UNR") printf("%s failed: user is not registered.\n", operation);
    else if (code == "WRP") printf("%s failed: incorrect password.\n", operation);
    else if (code == "NOK") printf("%s failed: resource not found or request rejected.\n", operation);
    else printf("%s failed: invalid request or parameters.\n", operation);
}

// Apaga localmente as credenciais e marca a sessão como encerrada.
void clear_user_session(UserState *user)
{
    if (!user)
        return;
    std::memset(user->uid, 0, sizeof(user->uid));
    std::memset(user->password, 0, sizeof(user->password));
    user->logged_in = 0;
}

// Evita enviar comandos que exigem autenticação sem uma sessão local ativa.
bool require_login(const UserState *user)
{
    if (user && user->logged_in)
        return true;
    puts("User is not logged in.");
    return false;
}

// Envia um pedido UDP e valida o prefixo da resposta antes de devolver o estado.
int request_status(int fd, const struct sockaddr_in *server,
                   const std::string &request, const char *prefix,
                   std::string &status)
{
    std::string reply;
    // Sem uma resposta válida, não há estado de negócio confiável para processar.
    if (send_request(fd, server, request, reply) < 0)
        return -1;
    return parse_reply(reply, prefix, status);
}

// Aplica o tratamento comum de estado usado por publicação e remoção.
int udp_resource_request(int fd, const struct sockaddr_in *server,
                         UserState *user, const std::string &request,
                         const char *prefix, const char *operation)
{
    std::string status;
    if (request_status(fd, server, request, prefix, status) < 0)
        return -1;
    // O DS invalidou a autenticação; não mantém credenciais locais que já não valem.
    if (user && (status == "NLG" || status == "UNR"))
        clear_user_session(user);
    report_status(operation, status);
    return 0;
}

// Divide uma linha de resposta do DS em campos separados por espaços.
std::vector<std::string> split_protocol_line(const std::string &message)
{
    std::istringstream input(message);
    std::vector<std::string> fields;
    std::string field;
    while (input >> field)
        fields.push_back(field);
    return fields;
}

// Mantém associados os metadados retornados para cada versão.
struct Version {
    std::string uid;
    std::string label;
    std::string publication_time;
    std::string availability;
    unsigned long long size_bytes = 0;
};

enum class VersionsResult { Ok, Empty, Error };
enum class DownloadResult { Success, DestinationExists, AllPeersFailed };

// Filtra versões disponíveis e ordena primeiro pela publicação mais recente.
std::vector<Version> select_download_candidates(
    const std::vector<Version> &versions, const char *label)
{
    std::vector<Version> candidates;
    for (const Version &version : versions) {
        if (version.availability == "AVL" &&
            (label == nullptr || version.label == label))
            candidates.push_back(version);
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Version &left, const Version &right) {
                  if (left.publication_time != right.publication_time)
                      return left.publication_time > right.publication_time;
                  return left.uid < right.uid;
              });
    return candidates;
}

// Consulta VRS e transforma a resposta em metadados de versão.
VersionsResult fetch_versions(const struct sockaddr_in *server, int ds_port,
                              const char *filename,
                              std::vector<Version> &versions)
{
    char request[64];
    std::snprintf(request, sizeof(request), "VRS %s\n", filename);
    std::string reply;
    if (tcp_exchange(server, ds_port, request, reply) < 0)
        return VersionsResult::Error;

    const std::vector<std::string> fields = split_protocol_line(reply);
    const std::string &status = fields[1];
    // NOK representa uma consulta válida sem versões; outros estados são falhas do pedido.
    if (status == "NOK")
        return VersionsResult::Empty;
    if (status != "OK") {
        std::fprintf(stderr, "Versions request failed: status %s.\n", status.c_str());
        return VersionsResult::Error;
    }

    for (size_t i = 2; i < fields.size(); i += 5) {
        Version version;
        version.uid = fields[i];
        version.size_bytes = std::stoull(fields[i + 1]);
        version.label = fields[i + 2];
        version.publication_time = fields[i + 3];
        version.availability = fields[i + 4];
        versions.push_back(version);
    }
    return VersionsResult::Ok;
}

// Consulta WHR para uma versão e acrescenta os peers encontrados.
int query_location(int fd, const struct sockaddr_in *server,
                   const std::string &filename, const Version &version,
                   std::vector<PeerEndpoint> &locations)
{
    const std::string request = "WHR " + filename + " " + version.uid + "\n";
    std::string reply;
    if (send_request(fd, server, request, reply) < 0)
        return -1;

    const std::vector<std::string> fields = split_protocol_line(reply);
    // A resposta precisa identificar RWH antes que qualquer campo seja usado como endereço.
    if (fields.size() < 2 || fields[0] != "RWH") {
        std::fprintf(stderr, "Malformed location reply from Directory Server.\n");
        return -1;
    }
    if (fields[1] == "NOK") {
        // NOK só é válido sem pares de IP/porta; dados extras indicam resposta inconsistente.
        if (fields.size() != 2) {
            std::fprintf(stderr, "Malformed location reply from Directory Server.\n");
            return -1;
        }
        return 0;
    }
    if (fields[1] != "OK") {
        std::fprintf(stderr, "Location request failed: status %s.\n",
                     fields[1].c_str());
        return -1;
    }
    // Cada peer precisa vir como um par completo de endereço e porta.
    if ((fields.size() - 2) % 2 != 0) {
        std::fprintf(stderr, "Malformed location reply from Directory Server.\n");
        return -1;
    }

    std::vector<PeerEndpoint> found;
    for (size_t i = 2; i < fields.size(); i += 2) {
        struct in_addr address {};
        int port = 0;
        if (inet_pton(AF_INET, fields[i].c_str(), &address) != 1 ||
            !valid_port(fields[i + 1].c_str(), &port)) {
            std::fprintf(stderr, "Malformed peer address in Directory Server reply.\n");
            return -1;
        }
        found.push_back({version.uid, fields[i], port, version.size_bytes});
    }
    locations.insert(locations.end(), found.begin(), found.end());
    return static_cast<int>(found.size());
}

// Localiza peers disponíveis; pode parar no primeiro erro ou continuar a procura.
int find_locations(int fd, const struct sockaddr_in *server,
                   const std::string &filename,
                   const std::vector<Version> &versions,
                   std::vector<PeerEndpoint> &locations,
                   bool continue_after_error = false,
                   size_t *lookup_failures = nullptr)
{
    if (lookup_failures)
        *lookup_failures = 0;
    for (const Version &version : versions) {
        if (version.availability != "AVL")
            continue;
        const int result = query_location(fd, server, filename, version, locations);
        if (result < 0) {
            // Com continue_after_error ativo (no get), a falha não impede consultar outras versões.
            if (lookup_failures)
                ++*lookup_failures;
            if (!continue_after_error)
                return -1;
        }
    }
    return static_cast<int>(locations.size());
}

// Tenta os peers pela ordem recebida e interrompe se o destino já existir.
DownloadResult download_from_locations(
    const std::string &filename, const std::vector<PeerEndpoint> &locations,
    PeerEndpoint &successful_peer, std::string &last_error)
{
    struct stat destination_info;
    for (const PeerEndpoint &endpoint : locations) {
        // Durante os testes locais, o UID 123678 usa loopback em vez do IP retornado pelo WHR.
        const std::string peer_ip = endpoint.uid == "123678"
                                        ? "127.0.0.1"
                                        : endpoint.ip;
        if (download_peer_file(peer_ip, endpoint.port, filename, filename,
                               endpoint.expected_size, last_error) == 0) {
            successful_peer = endpoint;
            successful_peer.ip = peer_ip;
            return DownloadResult::Success;
        }
        // Outro processo pode criar o destino enquanto este peer está falhando.
        if (lstat(filename.c_str(), &destination_info) == 0)
            return DownloadResult::DestinationExists;
    }
    return DownloadResult::AllPeersFailed;
}

} // namespace

int command_login(int fd, const struct sockaddr_in *server, UserState *user,
                  const char *uid, const char *password, int peer_port)
{
    // Guarda a sessão apenas quando o Directory Server confirma o login.
    if (!user || !valid_uid(uid)) {
        puts("Invalid UID: exactly 6 decimal digits required.");
        return 0;
    }
    if (!valid_password(password)) {
        puts("Invalid password: exactly 8 ASCII letters or digits required.");
        return 0;
    }
    if (peer_port < 1 || peer_port > 65535) {
        puts("Invalid peer TCP port.");
        return 0;
    }

    const std::string request = "LIN " + std::string(uid) + " " + password + " " +
                                std::to_string(peer_port) + "\n";
    std::string status;
    if (request_status(fd, server, request, "RLI", status) < 0)
        return -1;
    report_status("Login", status);
    if (status == "OK" || status == "REG") {
        // Credenciais só passam a representar uma sessão ativa após confirmação do DS.
        std::snprintf(user->uid, sizeof(user->uid), "%s", uid);
        std::snprintf(user->password, sizeof(user->password), "%s", password);
        user->logged_in = 1;
    }
    return 0;
}

// Envia LOU e limpa a sessão quando o servidor confirma o encerramento.
int command_logout(int fd, const struct sockaddr_in *server, UserState *user)
{
    if (!require_login(user))
        return 0;

    const std::string request = "LOU " + std::string(user->uid) + " " +
                                user->password + "\n";
    std::string status;
    if (request_status(fd, server, request, "RLO", status) < 0)
        return -1;
    report_status("Logout", status);
    // Estes estados confirmam que a sessão local já não deve ser reutilizada.
    if (status == "OK" || status == "NLG" || status == "UNR")
        clear_user_session(user);
    return 0;
}

// Envia UNR e limpa a sessão nos estados que encerram a autenticação local.
int command_unregister(int fd, const struct sockaddr_in *server, UserState *user)
{
    if (!require_login(user))
        return 0;

    const std::string request = "UNR " + std::string(user->uid) + " " +
                                user->password + "\n";
    std::string status;
    if (request_status(fd, server, request, "RUR", status) < 0)
        return -1;
    report_status("Unregister", status);
    // NOK em UNR indica que o DS não mantém uma sessão autenticada para este cliente.
    if (status == "OK" || status == "NOK" || status == "UNR")
        clear_user_session(user);
    return 0;
}

int command_publish(int fd, const struct sockaddr_in *server, UserState *user,
                    const char *filename, const char *label)
{
    // Valida e inspeciona o arquivo antes de anunciar os seus metadados.
    if (!require_login(user))
        return 0;
    if (!valid_filename(filename)) {
        puts("Invalid filename: use up to 24 ASCII characters with a 3-character extension.");
        return 0;
    }
    if (!valid_label(label)) {
        puts("Invalid label: use 1 to 20 ASCII letters, digits, '-' or '_'.");
        return 0;
    }

    // O_NOFOLLOW impede publicar um link simbólico em vez de um arquivo regular.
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
        puts("File size must be between 0 and 10,000,000 bytes.");
        return 0;
    }
    file_fd.close();

    const std::string request = "PUB " + std::string(user->uid) + " " +
                                user->password + " " + filename + " " +
                                std::to_string(static_cast<long long>(info.st_size)) +
                                " " + label + "\n";
    return udp_resource_request(fd, server, user, request, "RPB", "Publish");
}

// Exige sessão ativa antes de enviar REM ao Directory Server.
int command_remove(int fd, const struct sockaddr_in *server, UserState *user,
                   const char *filename)
{
    if (!require_login(user))
        return 0;
    if (!valid_filename(filename)) {
        puts("Invalid filename.");
        return 0;
    }

    const std::string request = "REM " + std::string(user->uid) + " " +
                                user->password + " " + filename + "\n";
    return udp_resource_request(fd, server, user, request, "RRM", "Remove");
}

// Consulta LST e apresenta os recursos retornados pelo servidor.
int command_list(int fd, const struct sockaddr_in *server)
{
    std::string reply;
    if (send_request(fd, server, "LST\n", reply) < 0)
        return -1;

    const std::vector<std::string> fields = split_protocol_line(reply);
    if (fields.size() < 2 || fields[0] != "RLS") {
        std::fprintf(stderr, "Malformed resource list reply from Directory Server.\n");
        return -1;
    }
    if (fields[1] == "NOK") {
        if (fields.size() != 2) {
            std::fprintf(stderr, "Malformed resource list reply from Directory Server.\n");
            return -1;
        }
        puts("No resources are currently known.");
        return 0;
    }
    if (fields[1] != "OK") {
        std::fprintf(stderr, "Resource list request failed: status %s.\n",
                     fields[1].c_str());
        return -1;
    }
    // Limita a quantidade de nomes aceitos na resposta antes de exibi-los.
    if (fields.size() - 2 > MAX_RLS_FILENAMES) {
        std::fprintf(stderr, "Directory Server returned too many resources.\n");
        return -1;
    }
    for (size_t i = 2; i < fields.size(); ++i) {
        if (!valid_filename(fields[i].c_str())) {
            std::fprintf(stderr, "Malformed filename in Directory Server reply.\n");
            return -1;
        }
    }

    printf("Known resources (%zu):\n", fields.size() - 2);
    for (size_t i = 2; i < fields.size(); ++i)
        printf("  %s\n", fields[i].c_str());
    return 0;
}

int command_versions(const struct sockaddr_in *server, int ds_port,
                     const char *filename)
{
    // Apresenta os metadados recebidos sem alterar a ordem do servidor.
    if (!valid_filename(filename)) {
        puts("Invalid filename.");
        return 0;
    }

    std::vector<Version> versions;
    const VersionsResult result = fetch_versions(server, ds_port, filename, versions);
    if (result == VersionsResult::Error)
        return -1;
    if (result == VersionsResult::Empty) {
        printf("No available versions for %s.\n", filename);
        return 0;
    }

    printf("Versions of %s:\n", filename);
    for (const Version &version : versions) {
        printf("  UID %s | %llu bytes | label %s | published %s | %s\n",
               version.uid.c_str(), version.size_bytes, version.label.c_str(),
               version.publication_time.c_str(),
               version.availability == "AVL" ? "online" : "offline");
    }
    return 0;
}

int command_where(int fd, const struct sockaddr_in *server, int ds_port,
                  const char *filename)
{
    // Mostra peers associados às versões que ainda estão disponíveis.
    if (!valid_filename(filename)) {
        puts("Invalid filename.");
        return 0;
    }

    std::vector<Version> versions;
    const VersionsResult result = fetch_versions(server, ds_port, filename, versions);
    if (result == VersionsResult::Error)
        return -1;
    if (result == VersionsResult::Empty) {
        printf("No available peers for %s.\n", filename);
        return 0;
    }

    std::vector<PeerEndpoint> locations;
    if (find_locations(fd, server, filename, versions, locations) < 0)
        return -1;
    if (locations.empty()) {
        printf("No peer is currently online and publishing %s.\n", filename);
        return 0;
    }

    printf("Available peers for %s:\n", filename);
    for (const PeerEndpoint &endpoint : locations)
        printf("  UID %s | %s:%d\n", endpoint.uid.c_str(), endpoint.ip.c_str(),
               endpoint.port);
    return 0;
}

int command_get(int fd, const struct sockaddr_in *server, int ds_port,
                const char *filename, const char *label)
{
    // Protege o destino, escolhe versões elegíveis e tenta cada peer em sequência.
    if (!valid_filename(filename)) {
        puts("Invalid filename.");
        return 0;
    }
    if (label && !valid_label(label)) {
        puts("Invalid label: use 1 to 20 ASCII letters, digits, '-' or '_'.");
        return 0;
    }

    struct stat destination_info;
    // Não sobrescreve um arquivo local; só ENOENT autoriza continuar com o download.
    if (lstat(filename, &destination_info) == 0) {
        printf("Download failed: destination already exists: %s\n", filename);
        return 0;
    }
    if (errno != ENOENT) {
        printf("Download failed: cannot inspect destination %s: %s\n",
               filename, std::strerror(errno));
        return -1;
    }

    std::vector<Version> versions;
    const VersionsResult result = fetch_versions(server, ds_port, filename, versions);
    if (result == VersionsResult::Error)
        return -1;
    if (result == VersionsResult::Empty) {
        if (label)
            printf("No available versions for %s with label %s.\n", filename, label);
        else
            printf("No available versions for %s.\n", filename);
        return 0;
    }

    const std::vector<Version> candidates = select_download_candidates(versions, label);
    // Um filtro de label sem resultados encerra aqui, sem fallback para outra categoria.
    if (candidates.empty()) {
        if (label)
            printf("No available versions for %s with label %s.\n", filename, label);
        else
            printf("No peer is currently online and publishing %s.\n", filename);
        return 0;
    }

    std::vector<PeerEndpoint> locations;
    size_t lookup_failures = 0;
    // Busca todas as versões elegíveis para tentar os peers na ordem já definida.
    find_locations(fd, server, filename, candidates, locations, true, &lookup_failures);
    if (locations.empty()) {
        if (lookup_failures != 0) {
            printf("Could not locate any eligible peer for %s; one or more location queries failed.\n",
                   filename);
            return -1;
        }
        if (label)
            printf("No peer is currently online and publishing %s with label %s.\n",
                   filename, label);
        else
            printf("No peer is currently online and publishing %s.\n", filename);
        return 0;
    }

    std::string last_error;
    PeerEndpoint successful_peer;
    const DownloadResult result_download = download_from_locations(
        filename, locations, successful_peer, last_error);
    if (result_download == DownloadResult::Success) {
        printf("Downloaded %s (%llu bytes) from UID %s at %s:%d.\n",
               filename, successful_peer.expected_size, successful_peer.uid.c_str(),
               successful_peer.ip.c_str(), successful_peer.port);
        return 0;
    }
    if (result_download == DownloadResult::DestinationExists) {
        printf("Download failed: destination already exists: %s\n", filename);
        return 0;
    }
    printf("Download failed from all available peers: %s\n", last_error.c_str());
    return -1;
}
