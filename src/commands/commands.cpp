#include "commands.h"

#include "console.h"
#include "network.h"
#include "peer.h"
#include "scoped_fd.h"

#include <algorithm>
#include <arpa/inet.h>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

namespace {

    //Representa o máximo de nomes que a aplicação aceita na resposta do comando list
    constexpr size_t MAX_RLS_FILENAMES = 50;
    // Máximo de downloads em segundo plano ao mesmo tempo (uma thread cada).
    constexpr size_t MAX_ACTIVE_DOWNLOADS = 8;

    // Arquivos com download em curso. São partilhados entre a interface e as threads de
    // download, por isso só são usados com downloads_mutex fechado.
    std::mutex downloads_mutex;
    std::condition_variable download_finished;
    std::set<std::string> active_downloads;

    // Converte o código de estado devolvido pelo DS numa mensagem para o usuário.
    void report_status(const std::string &operation, const std::string &code)
    {
        if (code == "OK") {
            say("%s successful.\n", operation.c_str());
            return;
        }
        if (code == "REG" && operation == "Login") {
            say("New user registered and logged in successfully.\n");
            return;
        }
        // NOK muda de sentido conforme o comando: senha errada no login, sessão
        // inexistente no unregister, publicação recusada no publish e recurso não
        // publicado por este usuário no remove.
        const char *reason = "invalid request or parameters";
        if (code == "NLG" || (code == "NOK" && operation == "Unregister"))
            reason = "user is not logged in";
        else if (code == "UNR")
            reason = "user is not registered";
        else if (code == "WRP" || (code == "NOK" && operation == "Login"))
            reason = "incorrect password";
        else if (code == "NOK" && operation == "Publish")
            reason = "publication rejected by the Directory Server";
        else if (code == "NOK" && operation == "Remove")
            reason = "resource not found (not published by this user)";
        say("%s failed: %s.\n", operation.c_str(), reason);
    }

    // Apaga localmente as credenciais e marca a sessão como encerrada.
    void clear_user_session(UserState *user)
    {
        *user = UserState{};
    }

    // Evita enviar comandos que exigem autenticação sem uma sessão local ativa.
    bool require_login(const UserState *user)
    {
        if (user->logged_in)
            return true;
        say("User is not logged in.\n");
        return false;
    }

    // Envia um pedido UDP e extrai o status de uma resposta "<prefix> status".
    int request_status(int fd, const struct sockaddr_in *server,
                    const std::string &request, const char *prefix,
                    std::string &status)
    {
        std::string reply;
        if (send_request(fd, server, request, reply) < 0)
            return -1;
        // Uma resposta fora do formato (por exemplo, só "ERR") é avisada ao usuário.
        const std::vector<std::string> fields = split_protocol_line(reply);
        if (!check_reply(fields, prefix, 2, 2))
            return -1;
        status = fields[1];
        return 0;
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
        if (status == "NLG" || status == "UNR")
            clear_user_session(user);
        report_status(operation, status);
        return 0;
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

    // Consulta VRS (por TCP) e transforma a resposta em metadados de versão.
    // Cada entrada é "UID Fsize label data AVL|NAV"; a data vai até AVL/NAV e pode ter espaços.
    VersionsResult fetch_versions(const struct sockaddr_in *server, const char *filename,
                                std::vector<Version> &versions)
    {
        std::string reply;
        if (tcp_exchange(server, "VRS " + std::string(filename) + "\n", reply) < 0)
            return VersionsResult::Error;

        const std::vector<std::string> fields = split_protocol_line(reply);
        if (!check_reply(fields, "RVR", 2))
            return VersionsResult::Error;
        // NOK representa uma consulta válida sem versões; outros estados são falhas do pedido.
        if (fields[1] == "NOK")
            return VersionsResult::Empty;
        if (fields[1] != "OK") {
            say_error("Versions request failed: status %s.\n", fields[1].c_str());
            return VersionsResult::Error;
        }

        for (size_t i = 2; i < fields.size();) {
            size_t end = i + 3;
            while (end < fields.size() && fields[end] != "AVL" && fields[end] != "NAV")
                ++end;
            Version version;
            // Exige UID, Fsize, label, pelo menos uma palavra de data e AVL/NAV.
            if (end >= fields.size() || end == i + 3 || !valid_uid(fields[i].c_str()) ||
                !parse_file_size(fields[i + 1], version.size_bytes) ||
                !valid_label(fields[i + 2].c_str())) {
                say_error("Invalid version entry in Directory Server reply.\n");
                return VersionsResult::Error;
            }
            version.uid = fields[i];
            version.label = fields[i + 2];
            for (size_t k = i + 3; k < end; ++k) {
                if (!version.publication_time.empty())
                    version.publication_time += ' ';
                version.publication_time += fields[k];
            }
            version.availability = fields[end];
            versions.push_back(version);
            i = end + 1;
        }
        return VersionsResult::Ok;
    }

    // Pergunta ao DS (WHR) o IP e a porta do peer que publica filename com este UID.
    // Devolve false se o peer já não estiver ativo ou se a resposta for inválida.
    bool locate_peer(int fd, const struct sockaddr_in *server, const std::string &filename,
                    const std::string &uid, std::string &ip, int &port)
    {
        std::string reply;
        if (send_request(fd, server, "WHR " + filename + " " + uid + "\n", reply) < 0)
            return false;
        const std::vector<std::string> fields = split_protocol_line(reply);
        if (!check_reply(fields, "RWH", 2) || fields[1] == "NOK")
            return false;
        // O pedido é para um só UID, por isso usa o primeiro par IP/porta.
        struct in_addr address {};
        if (fields[1] != "OK" || fields.size() < 4 ||
            inet_pton(AF_INET, fields[2].c_str(), &address) != 1 ||
            !valid_port(fields[3].c_str(), &port)) {
            say_error("Invalid location reply from Directory Server.\n");
            return false;
        }
        ip = fields[2];
        return true;
    }

    // Faz o get completo: VRS e depois, da versão mais recente para a mais antiga, WHR e
    // GET até uma transferência dar certo. Cada mensagem diz de que arquivo é, porque os
    // avisos de vários downloads podem aparecer seguidos.
    void download_file(int udp_fd, const struct sockaddr_in *server, const char *filename,
                    const char *label)
    {
        std::vector<Version> versions;
        if (fetch_versions(server, filename, versions) == VersionsResult::Error) {
            say("Download of %s failed: could not get its versions from the Directory Server.\n",
                filename);
            return;
        }

        // Versões online com a label pedida, da mais recente para a mais antiga.
        const std::vector<Version> candidates = select_download_candidates(versions, label);
        if (candidates.empty()) {
            say("Download of %s failed: no online peer is publishing it%s%s.\n", filename,
                label ? " with label " : "", label ? label : "");
            return;
        }

        // Tenta cada versão por ordem: WHR, depois GET; se falhar, passa para a seguinte.
        for (const Version &version : candidates) {
            std::string ip, error;
            int port = 0;
            if (!locate_peer(udp_fd, server, filename, version.uid, ip, port)) {
                say("Download of %s from UID %s skipped: the peer is no longer online.\n",
                    filename, version.uid.c_str());
                continue;
            }
            if (download_peer_file(ip, port, filename, filename, version.size_bytes, error) == 0) {
                say("Download of %s completed successfully: %llu bytes from UID %s "
                    "(label %s, published %s).\nSaved as ./%s\n",
                    filename, version.size_bytes, version.uid.c_str(), version.label.c_str(),
                    version.publication_time.c_str(), filename);
                return;
            }
            say("Download of %s from UID %s failed: %s\n", filename, version.uid.c_str(),
                error.c_str());
        }
        say("Download of %s failed: no available version could be transferred.\n", filename);
    }

    // Corpo da thread de cada download. Usa um socket UDP próprio: o da interface fica
    // livre para os outros comandos, sem risco de uma resposta ir para a thread errada.
    void run_download(struct sockaddr_in server, std::string filename, std::string label)
    {
        // Tudo o que o download escrever é mostrado de uma vez quando ele terminar.
        std::string messages;
        capture_messages(&messages);
        {
            // Serve para capturar as mensagens que o download produz.
            ScopedFd udp_fd(create_udp_socket());
            if (udp_fd.get() < 0)
                say("Download of %s failed: could not create a UDP socket.\n", filename.c_str());
            else
                download_file(udp_fd.get(), &server, filename.c_str(),
                            label.empty() ? nullptr : label.c_str());
        }
        capture_messages(nullptr);
        console_notify(messages);

        // Último acesso ao estado partilhado. O aviso já foi entregue, por isso quem
        // espera pelos downloads (exit, fim da entrada) não sai antes de ele aparecer.
        std::lock_guard<std::mutex> lock(downloads_mutex);
        active_downloads.erase(filename);
        download_finished.notify_all();
    }
} // namespace

int command_login(int fd, const struct sockaddr_in *server, UserState *user,
                  const char *uid, const char *password, int peer_port)
{
    // Guarda a sessão apenas quando o Directory Server confirma o login.
    if (!valid_uid(uid)) {
        say("Invalid UID: exactly 6 decimal digits required.\n");
        return 0;
    }
    if (!valid_password(password)) {
        say("Invalid password: exactly 8 ASCII letters or digits required.\n");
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
        say("Invalid filename: use up to 24 ASCII characters with a 3-character extension.\n");
        return 0;
    }
    if (!valid_label(label)) {
        say("Invalid label: use 1 to 20 ASCII letters, digits, '-' or '_'.\n");
        return 0;
    }

    // lstat não segue links simbólicos: só um arquivo regular pode ser publicado.
    struct stat info;
    if (lstat(filename, &info) < 0 || !S_ISREG(info.st_mode)) {
        say("File does not exist in the current directory: %s\n", filename);
        return 0;
    }
    if (info.st_size > MAX_FILE_SIZE) {
        say("File size must be between 0 and 10,000,000 bytes.\n");
        return 0;
    }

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
        say("Invalid filename.\n");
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
    // Aceita no máximo 50 nomes depois de "RLS OK".
    if (!check_reply(fields, "RLS", 2, 2 + MAX_RLS_FILENAMES))
        return -1;
    if (fields[1] == "NOK") {
        say("No resources are currently known.\n");
        return 0;
    }
    if (fields[1] != "OK") {
        say_error("Resource list request failed: status %s.\n", fields[1].c_str());
        return -1;
    }
    for (size_t i = 2; i < fields.size(); ++i) {
        if (!valid_filename(fields[i].c_str())) {
            say_error("Malformed filename in Directory Server reply.\n");
            return -1;
        }
    }

    say("Known resources (%zu):\n", fields.size() - 2);
    for (size_t i = 2; i < fields.size(); ++i)
        say("  %s\n", fields[i].c_str());
    return 0;
}

int command_versions(const struct sockaddr_in *server, const char *filename)
{
    // Apresenta os metadados recebidos sem alterar a ordem do servidor.
    if (!valid_filename(filename)) {
        say("Invalid filename.\n");
        return 0;
    }

    std::vector<Version> versions;
    const VersionsResult result = fetch_versions(server, filename, versions);
    if (result == VersionsResult::Error)
        return -1;
    if (result == VersionsResult::Empty) {
        say("No available versions for %s.\n", filename);
        return 0;
    }

    say("Versions of %s:\n", filename);
    for (const Version &version : versions) {
        say("  UID %s | %llu bytes | label %s | published %s | %s\n",
            version.uid.c_str(), version.size_bytes, version.label.c_str(),
            version.publication_time.c_str(),
            version.availability == "AVL" ? "online" : "offline");
    }
    return 0;
}

int command_where(int fd, const struct sockaddr_in *server, const char *filename)
{
    // Mostra os peers online na mesma ordem em que o get os tentaria.
    if (!valid_filename(filename)) {
        say("Invalid filename.\n");
        return 0;
    }
    std::vector<Version> versions;
    if (fetch_versions(server, filename, versions) == VersionsResult::Error)
        return -1;

    bool found = false;
    for (const Version &version : select_download_candidates(versions, nullptr)) {
        std::string ip;
        int port = 0;
        if (!locate_peer(fd, server, filename, version.uid, ip, port))
            continue;
        if (!found)
            say("Available peers for %s (most recent first):\n", filename);
        say("  UID %s | %s:%d | label %s | published %s\n", version.uid.c_str(),
            ip.c_str(), port, version.label.c_str(), version.publication_time.c_str());
        found = true;
    }
    if (!found)
        say("No peer is currently online and publishing %s.\n", filename);
    return 0;
}

int command_get(const struct sockaddr_in *server, const char *filename, const char *label)
{
    // Valida já, para o erro aparecer na hora; o download corre numa thread própria.
    if (!valid_filename(filename)) {
        say("Invalid filename.\n");
        return 0;
    }
    if (label && !valid_label(label)) {
        say("Invalid label: use 1 to 20 ASCII letters, digits, '-' or '_'.\n");
        return 0;
    }
    {
        // Dois downloads do mesmo arquivo gravariam no mesmo filename.tmp.
        std::lock_guard<std::mutex> lock(downloads_mutex);
        
        // Depois impede que o mesmo ficheiro seja descarregado duas vezes simultaneamente
        if (active_downloads.count(filename) > 0) {
            say("A download of %s is already in progress.\n", filename);
            return 0;
        }

        //Também impõe o máximo de oito downloads
        if (active_downloads.size() >= MAX_ACTIVE_DOWNLOADS) {
            say("Too many downloads in progress (maximum %zu); wait for one to finish.\n",
                MAX_ACTIVE_DOWNLOADS);
            return 0;
        }

        active_downloads.insert(filename);
    }

    // Cria uma thread e separa a sua gestão da thread principal
    try {
        std::thread(run_download, *server, std::string(filename),
                    std::string(label ? label : "")).detach();
    } catch (const std::exception &exception) {
        std::lock_guard<std::mutex> lock(downloads_mutex);
        active_downloads.erase(filename);
        say("Could not start the download of %s: %s\n", filename, exception.what());
        return -1;
    }
    say("Downloading %s in the background.\n", filename);
    return 0;
}

// downloads_in_progress()
std::vector<std::string> downloads_in_progress()
{
    std::lock_guard<std::mutex> lock(downloads_mutex);
    return std::vector<std::string>(active_downloads.begin(), active_downloads.end());
}

// Esta função faz a aplicação esperar até que todos os downloads terminem
void wait_for_downloads()
{
    std::unique_lock<std::mutex> lock(downloads_mutex);
    download_finished.wait(lock, [] { return active_downloads.empty(); });
}
