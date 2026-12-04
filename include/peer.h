#ifndef PEER_H
#define PEER_H

// Transferência de arquivos entre peers por TCP (GET / RGT).
#include <string>

// Abre o listener TCP em port e atende cada GET numa thread própria.
// O servidor fica ativo até o processo terminar.
bool start_peer_server(int port, std::string &error);

// Baixa filename de um peer, confere o tamanho esperado e grava em destination
// (passando por destination.tmp, que é apagado se algo falhar).
int download_peer_file(const std::string &peer_ip, int peer_port,
                       const std::string &filename,
                       const std::string &destination,
                       unsigned long long expected_size,
                       std::string &error);

#endif
