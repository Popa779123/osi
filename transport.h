#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <windows.h>

#include <cstddef>
#include <string>

class Connection
{
public:
    Connection() = default;
    ~Connection();

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    Connection(Connection&& other) noexcept;
    Connection& operator=(Connection&& other) noexcept;

    static Connection fromPipe(HANDLE pipe);
    static Connection fromSocket(SOCKET socket);

    bool isValid() const;
    bool isPipe() const;

    bool sendAll(const void* data, std::size_t size);
    bool recvAll(void* data, std::size_t size);

    void close();

private:
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    SOCKET socket_ = INVALID_SOCKET;

    void swap(Connection& other) noexcept;
};

std::string localPipePath(const std::string& pipeName);

std::string remotePipePath(const std::string& server, const std::string& pipeName);

HANDLE createPipeInstance(const std::string& fullPipePath, std::string& error);

bool acceptPipeClient(const std::string& fullPipePath,
                      Connection& connection,
                      std::string& error);

Connection connectPipe(const std::string& fullPipePath,
                       int timeoutMs,
                       std::string& error);

bool startupWinsock(std::string& error);
void shutdownWinsock();

Connection connectTcp(const std::string& host,
                      int port,
                      std::string& error);

SOCKET createTcpListener(int port, std::string& error);
