#ifndef NETWORK_H
#define NETWORK_H

// Todo o I/O de sockets: UDP e TCP com o Directory Server, ligações entre peers e listener.
#include <netinet/in.h>
#include <stddef.h>
#include <string>

// Espera máxima pela resposta UDP e por cada leitura/escrita TCP sem progresso.
constexpr int UDP_TIMEOUT_SECONDS = 10;
constexpr int TCP_TIMEOUT_SECONDS = 30;

// Preenche um endereço IPv4; devolve -1 se o IP ou a porta forem inválidos.
int make_server_address(struct sockaddr_in *address, const char *ip, int port);
// Aplica SO_RCVTIMEO e SO_SNDTIMEO: uma operação parada além do limite falha.
int set_timeouts(int fd, int seconds);

// Cria o socket UDP usado para falar com o Directory Server, já com timeout.
int create_udp_socket(void);
// Envia um pedido UDP ao DS e recebe a resposta (uma linha terminada em '\n').
int send_request(int fd, const struct sockaddr_in *server,
                 const std::string &request, std::string &reply);

// Abre uma ligação TCP com timeouts; devolve o descritor ou -1.
int tcp_connect(const struct sockaddr_in *address);
// Envia um pedido TCP ao DS e lê a linha de resposta.
int tcp_exchange(const struct sockaddr_in *server, const std::string &request,
                 std::string &reply);
// Cria o socket TCP que recebe os pedidos GET de outros peers.
int tcp_listen(int port, std::string &error);

// Laços que tratam envios e leituras parciais; timeout ou fecho antecipado é erro.
int write_all(int fd, const char *data, size_t length);
int read_exact(int fd, char *data, size_t length);
// Lê até '\n', que não fica em line; falha se a linha passar de max_length bytes.
int read_line(int fd, std::string &line, size_t max_length);
// Lê até ' ' ou '\n' e devolve o separador encontrado, ou -1 em erro.
int read_word(int fd, std::string &word, size_t max_length);

#endif
