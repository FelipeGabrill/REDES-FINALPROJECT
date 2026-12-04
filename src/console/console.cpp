#include "console.h"

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <system_error>

namespace {

// Protege o terminal e o estado abaixo, partilhados com as threads de download.
std::mutex console_mutex;
// true enquanto a interface está parada no prompt, à espera de um comando.
bool at_prompt = false;
// Avisos de downloads que terminaram enquanto um comando corria.
std::string pending;

// Destino das mensagens desta thread; nullptr escreve direto no terminal.
thread_local std::string *captured = nullptr;

void write_message(FILE *stream, const char *format, va_list args)
{
    if (captured == nullptr) {
        std::vfprintf(stream, format, args);
        return;
    }
    char text[1024];
    std::vsnprintf(text, sizeof(text), format, args);
    captured->append(text);
}

} // namespace

void say(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    write_message(stdout, format, args);
    va_end(args);
}

void say_error(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    write_message(stderr, format, args);
    va_end(args);
}

void say_errno(const char *what)
{
    // generic_category().message() é seguro entre threads; o strerror do macOS não é.
    say_error("%s: %s\n", what, std::generic_category().message(errno).c_str());
}

void capture_messages(std::string *destination)
{
    captured = destination;
}

void console_prompt()
{
    std::lock_guard<std::mutex> lock(console_mutex);
    std::fputs(pending.c_str(), stdout);
    pending.clear();
    std::fputs("> ", stdout);
    std::fflush(stdout);
    at_prompt = true;
}

void console_busy()
{
    std::lock_guard<std::mutex> lock(console_mutex);
    at_prompt = false;
}

void console_flush()
{
    std::lock_guard<std::mutex> lock(console_mutex);
    std::fputs(pending.c_str(), stdout);
    pending.clear();
    std::fflush(stdout);
}

void console_notify(const std::string &message)
{
    std::lock_guard<std::mutex> lock(console_mutex);
    if (!at_prompt) {
        pending += message;
        return;
    }
    // A interface está parada no prompt: mostra o aviso numa linha nova e repete o prompt.
    std::fputs(("\n" + message + "> ").c_str(), stdout);
    std::fflush(stdout);
}
