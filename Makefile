# Compilador e opções usados para gerar o cliente em C++17.
CXX = g++
CXXFLAGS = -g -Wall -Wextra -Wpedantic -std=c++17 -pthread -Iinclude

# O executável reúne os módulos da interface, console, rede, protocolo, comandos e peers.
TARGET = user
SOURCES = src/app/user.cpp src/console/console.cpp src/network/network.cpp src/protocol/protocol.cpp src/commands/commands.cpp src/peer/peer.cpp
OBJECTS = $(SOURCES:.cpp=.o)
HEADERS = $(wildcard include/*.h)

.PHONY: all clean

all: $(TARGET)

# Liga os objetos compilados para produzir o cliente.
$(TARGET): $(OBJECTS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJECTS)

$(OBJECTS): $(HEADERS)

src/%.o: src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Remove o executável e todos os objetos gerados.
clean:
	rm -f $(TARGET) $(OBJECTS)
