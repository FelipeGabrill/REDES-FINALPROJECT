#ifndef NETWORK_H
#define NETWORK_H

// Transporte de rede usado para comunicar com o Directory Server.
#include <netinet/in.h>
#include <string>

int create_udp_socket(void);
// Constrói um endereço IPv4 depois de validar o IP e a porta.
int make_server_address(struct sockaddr_in *address,
                        const char *ds_ip, int ds_port);
// Conecta um socket TCP com o limite de tempo indicado pelo chamador.
int connect_tcp_with_timeout(int fd, const struct sockaddr_in *address,
                             int timeout_ms);
// Envia um pedido TCP e lê uma resposta terminada por nova linha.
int tcp_exchange(const struct sockaddr_in *server, int port,
                 const char *request, std::string &reply);

#endif
