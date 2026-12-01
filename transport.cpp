#include "transport.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <sddl.h>

#include <algorithm>
#include <cstdio>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")

namespace
{
    std::string winErrorText(DWORD code)
    {
        char* buffer = nullptr;
        const DWORD length = FormatMessageA(
            FORMAT_MESSAGE_ALLOCATE_BUFFER |
            FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS,
            nullptr,
            code,
            MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
            reinterpret_cast<char*>(&buffer),
            0,
            nullptr);

        std::string text;
        if (length != 0 && buffer != nullptr)
        {
            text.assign(buffer, length);
            while (!text.empty() &&
                   (text.back() == '\r' || text.back() == '\n' || text.back() == ' '))
            {
                text.pop_back();
            }
        }
        if (buffer != nullptr)
            LocalFree(buffer);

        if (text.empty())
            text = "error " + std::to_string(code);
        return text;
    }

    std::string socketErrorText()
    {
        return "socket error " + std::to_string(WSAGetLastError());
    }
}

Connection::~Connection()
{
    close();
}

Connection::Connection(Connection&& other) noexcept
{
    swap(other);
}

Connection& Connection::operator=(Connection&& other) noexcept
{
    if (this != &other)
    {
        close();
        swap(other);
    }
    return *this;
}

void Connection::swap(Connection& other) noexcept
{
    std::swap(pipe_, other.pipe_);
    std::swap(socket_, other.socket_);
}

Connection Connection::fromPipe(HANDLE pipe)
{
    Connection connection;
    connection.pipe_ = pipe;
    return connection;
}

Connection Connection::fromSocket(SOCKET socket)
{
    Connection connection;
    connection.socket_ = socket;
    return connection;
}

bool Connection::isValid() const
{
    return pipe_ != INVALID_HANDLE_VALUE || socket_ != INVALID_SOCKET;
}

bool Connection::isPipe() const
{
    return pipe_ != INVALID_HANDLE_VALUE;
}

bool Connection::sendAll(const void* data, std::size_t size)
{
    const char* cursor = static_cast<const char*>(data);

    while (size > 0)
    {
        const std::size_t chunk = std::min<std::size_t>(size, 1u << 20);

        if (pipe_ != INVALID_HANDLE_VALUE)
        {
            DWORD written = 0;
            if (!WriteFile(pipe_, cursor, static_cast<DWORD>(chunk), &written, nullptr) ||
                written == 0)
            {
                return false;
            }
            cursor += written;
            size -= written;
        }
        else if (socket_ != INVALID_SOCKET)
        {
            const int sent = ::send(socket_, cursor, static_cast<int>(chunk), 0);
            if (sent == SOCKET_ERROR || sent == 0)
                return false;
            cursor += sent;
            size -= static_cast<std::size_t>(sent);
        }
        else
        {
            return false;
        }
    }

    return true;
}

bool Connection::recvAll(void* data, std::size_t size)
{
    char* cursor = static_cast<char*>(data);

    while (size > 0)
    {
        const std::size_t chunk = std::min<std::size_t>(size, 1u << 20);

        if (pipe_ != INVALID_HANDLE_VALUE)
        {
            DWORD received = 0;
            if (!ReadFile(pipe_, cursor, static_cast<DWORD>(chunk), &received, nullptr) ||
                received == 0)
            {
                return false;
            }
            cursor += received;
            size -= received;
        }
        else if (socket_ != INVALID_SOCKET)
        {
            const int received = ::recv(socket_, cursor, static_cast<int>(chunk), 0);
            if (received == SOCKET_ERROR || received == 0)
                return false;
            cursor += received;
            size -= static_cast<std::size_t>(received);
        }
        else
        {
            return false;
        }
    }

    return true;
}

void Connection::close()
{
    if (pipe_ != INVALID_HANDLE_VALUE)
    {
        CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
    }
    if (socket_ != INVALID_SOCKET)
    {
        closesocket(socket_);
        socket_ = INVALID_SOCKET;
    }
}

std::string localPipePath(const std::string& pipeName)
{
    return "\\\\.\\pipe\\" + pipeName;
}

std::string remotePipePath(const std::string& server, const std::string& pipeName)
{
    std::string host = server;
    while (!host.empty() && (host.front() == '\\' || host.front() == '/'))
        host.erase(host.begin());

    if (host.empty() || host == "." || host == "local")
        return localPipePath(pipeName);

    return "\\\\" + host + "\\pipe\\" + pipeName;
}

HANDLE createPipeInstance(const std::string& fullPipePath, std::string& error)
{
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(
            "D:(A;;GA;;;WD)(A;;GA;;;AN)",
            SDDL_REVISION_1,
            &descriptor,
            nullptr))
    {
        error = "ConvertStringSecurityDescriptor failed: " + winErrorText(GetLastError());
        return INVALID_HANDLE_VALUE;
    }

    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;

    HANDLE pipe = CreateNamedPipeA(
        fullPipePath.c_str(),
        PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES,
        64 * 1024,
        64 * 1024,
        0,
        &attributes);

    const DWORD lastError = GetLastError();
    LocalFree(descriptor);

    if (pipe == INVALID_HANDLE_VALUE)
    {
        error = "CreateNamedPipe(\"" + fullPipePath + "\") failed: " +
                winErrorText(lastError);
    }

    return pipe;
}

bool acceptPipeClient(const std::string& fullPipePath,
                      Connection& connection,
                      std::string& error)
{
    HANDLE pipe = createPipeInstance(fullPipePath, error);
    if (pipe == INVALID_HANDLE_VALUE)
        return false;

    if (!ConnectNamedPipe(pipe, nullptr))
    {
        const DWORD lastError = GetLastError();
        if (lastError != ERROR_PIPE_CONNECTED)
        {
            error = "ConnectNamedPipe failed: " + winErrorText(lastError);
            CloseHandle(pipe);
            return false;
        }
    }

    connection = Connection::fromPipe(pipe);
    return true;
}

Connection connectPipe(const std::string& fullPipePath,
                       int timeoutMs,
                       std::string& error)
{
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    DWORD lastError = ERROR_FILE_NOT_FOUND;

    while (true)
    {
        HANDLE pipe = CreateFileA(
            fullPipePath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);

        if (pipe != INVALID_HANDLE_VALUE)
            return Connection::fromPipe(pipe);

        lastError = GetLastError();

        if (lastError == ERROR_ACCESS_DENIED)
        {
            error = "Access denied while opening " + fullPipePath +
                    ". Check SMB sharing/credentials (net use \\\\server\\IPC$).";
            return Connection();
        }

        if (lastError != ERROR_FILE_NOT_FOUND &&
            lastError != ERROR_PIPE_BUSY &&
            lastError != ERROR_PIPE_NOT_CONNECTED)
        {
            error = "Cannot open " + fullPipePath + ": " + winErrorText(lastError);
            return Connection();
        }

        if (GetTickCount64() >= deadline)
        {
            error = "Timed out waiting for " + fullPipePath + ": " +
                    winErrorText(lastError);
            return Connection();
        }

        if (lastError == ERROR_PIPE_BUSY)
            WaitNamedPipeA(fullPipePath.c_str(), 500);
        else
            Sleep(200);
    }
}

bool startupWinsock(std::string& error)
{
    WSADATA data{};
    const int result = WSAStartup(MAKEWORD(2, 2), &data);
    if (result != 0)
    {
        error = "WSAStartup failed: " + std::to_string(result);
        return false;
    }
    return true;
}

void shutdownWinsock()
{
    WSACleanup();
}

Connection connectTcp(const std::string& host, int port, std::string& error)
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* results = nullptr;
    const std::string portText = std::to_string(port);
    const int lookup = getaddrinfo(host.c_str(), portText.c_str(), &hints, &results);
    if (lookup != 0)
    {
        error = "getaddrinfo(" + host + ") failed: " + std::to_string(lookup);
        return Connection();
    }

    std::string lastError = "no address";
    for (addrinfo* address = results; address != nullptr; address = address->ai_next)
    {
        SOCKET socket = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (socket == INVALID_SOCKET)
        {
            lastError = socketErrorText();
            continue;
        }

        if (::connect(socket, address->ai_addr, static_cast<int>(address->ai_addrlen)) == 0)
        {
            freeaddrinfo(results);
            return Connection::fromSocket(socket);
        }

        lastError = socketErrorText();
        closesocket(socket);
    }

    freeaddrinfo(results);
    error = "Cannot connect to " + host + ":" + portText + " (" + lastError + ")";
    return Connection();
}

SOCKET createTcpListener(int port, std::string& error)
{
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;

    addrinfo* results = nullptr;
    const std::string portText = std::to_string(port);
    const int lookup = getaddrinfo(nullptr, portText.c_str(), &hints, &results);
    if (lookup != 0)
    {
        error = "getaddrinfo failed: " + std::to_string(lookup);
        return INVALID_SOCKET;
    }

    SOCKET listener = INVALID_SOCKET;
    std::string lastError = "no address";

    for (addrinfo* address = results; address != nullptr; address = address->ai_next)
    {
        SOCKET socket = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (socket == INVALID_SOCKET)
        {
            lastError = socketErrorText();
            continue;
        }

        BOOL reuse = TRUE;
        setsockopt(socket, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        if (::bind(socket, address->ai_addr, static_cast<int>(address->ai_addrlen)) == SOCKET_ERROR)
        {
            lastError = socketErrorText();
            closesocket(socket);
            continue;
        }

        if (::listen(socket, SOMAXCONN) == SOCKET_ERROR)
        {
            lastError = socketErrorText();
            closesocket(socket);
            continue;
        }

        listener = socket;
        break;
    }

    freeaddrinfo(results);

    if (listener == INVALID_SOCKET)
        error = "Cannot listen on port " + portText + " (" + lastError + ")";

    return listener;
}
