#ifndef CONSOLE_H
#define CONSOLE_H

// Saída para o terminal, partilhada pela interface e pelos downloads em segundo plano.
#include <string>

// Escrevem uma mensagem para o usuário: say como printf (stdout), say_error em
// stderr e say_errno como perror. Numa thread que chamou capture_messages, o texto
// é guardado em vez de ir para o terminal.
[[gnu::format(printf, 1, 2)]] void say(const char *format, ...);
[[gnu::format(printf, 1, 2)]] void say_error(const char *format, ...);
void say_errno(const char *what);

// Desvia as mensagens desta thread para destination (nullptr volta ao terminal).
void capture_messages(std::string *destination);

// Mostra os avisos que chegaram enquanto um comando corria e o prompt "> ". Até
// console_busy(), um aviso novo aparece na hora, seguido de um novo prompt.
void console_prompt();
// A interface vai executar um comando: os avisos esperam pelo próximo prompt, para
// não se misturarem com a saída do comando.
void console_busy();
// Mostra os avisos que ainda estavam à espera (usado ao sair).
void console_flush();
// Mostra o resultado de um download em segundo plano (chamado pela thread dele).
void console_notify(const std::string &message);

#endif
