#include "common.h"
#include "transport.h"

#include <winsock2.h>

#include <stdexcept>

namespace
{
    struct ClientConfig
    {
        bool useTcp = false;
        std::string pipeName = "EmployeePipe";
        std::string pipeServer;
        std::string tcpHost = "127.0.0.1";
        int tcpPort = 5555;
    };

    void printUsage(const char* program)
    {
        std::cout << "Usage:\n"
                  << "  " << program << " --pipe <pipeName> [server|local]\n"
                  << "  " << program << " --tcp <host> <port>\n"
                  << "Without arguments the client asks for connection parameters.\n";
    }

    bool parseArguments(int argc, char** argv, ClientConfig& config, bool& specified)
    {
        specified = false;
        if (argc < 2)
            return true;

        const std::string first = argv[1];
        if (first == "--pipe")
        {
            if (argc < 3)
                return false;
            config.useTcp = false;
            config.pipeName = argv[2];
            if (argc >= 4)
                config.pipeServer = argv[3];
            specified = true;
            return true;
        }

        if (first == "--tcp")
        {
            if (argc < 4)
                return false;
            config.useTcp = true;
            config.tcpHost = argv[2];
            try
            {
                config.tcpPort = std::stoi(argv[3]);
            }
            catch (...)
            {
                return false;
            }
            specified = true;
            return true;
        }

        return false;
    }

    Connection connectTcpWithRetry(const std::string& host,
                                   int port,
                                   int timeoutMs,
                                   std::string& error)
    {
        const ULONGLONG deadline =
            GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);

        while (true)
        {
            Connection connection = connectTcp(host, port, error);
            if (connection.isValid())
                return connection;

            if (GetTickCount64() >= deadline)
                return Connection();

            Sleep(300);
        }
    }

    bool sendRequest(Connection& connection, const PipeMessage& request)
    {
        return connection.sendAll(&request, sizeof(request));
    }

    bool receiveReply(Connection& connection, PipeMessage& reply)
    {
        return connection.recvAll(&reply, sizeof(reply));
    }

    bool releaseRecord(Connection& connection)
    {
        PipeMessage request;
        request.type = MsgType::ReleaseRecord;
        if (!sendRequest(connection, request))
        {
            std::cout << "Connection lost while releasing the record.\n";
            return false;
        }

        PipeMessage reply;
        if (!receiveReply(connection, reply))
        {
            std::cout << "Connection lost while releasing the record.\n";
            return false;
        }

        std::cout << "Server: " << messageText(reply) << '\n';
        return true;
    }

    void readRecord(Connection& connection)
    {
        const int key = promptInt("Employee ID: ", -1);
        if (key <= 0)
        {
            std::cout << "Invalid employee ID.\n";
            return;
        }

        PipeMessage request;
        request.type = MsgType::ReadRequest;
        request.key = key;

        if (!sendRequest(connection, request))
        {
            std::cout << "Connection lost.\n";
            return;
        }

        PipeMessage reply;
        if (!receiveReply(connection, reply))
        {
            std::cout << "Connection lost.\n";
            return;
        }

        if (reply.type == MsgType::ErrorReply)
        {
            std::cout << "Server error: " << messageText(reply) << '\n';
            return;
        }

        if (reply.type != MsgType::RecordReply)
        {
            std::cout << "Unexpected server reply.\n";
            return;
        }

        if (!reply.found)
        {
            std::cout << "Server: " << messageText(reply) << '\n';
            return;
        }

        std::cout << "Record received from the server:\n";
        printEmployee(reply.rec);

        promptLine("Press Enter to release the record...");
        releaseRecord(connection);
    }

    void modifyRecord(Connection& connection)
    {
        const int key = promptInt("Employee ID: ", -1);
        if (key <= 0)
        {
            std::cout << "Invalid employee ID.\n";
            return;
        }

        PipeMessage request;
        request.type = MsgType::WriteRequest;
        request.key = key;

        if (!sendRequest(connection, request))
        {
            std::cout << "Connection lost.\n";
            return;
        }

        PipeMessage reply;
        if (!receiveReply(connection, reply))
        {
            std::cout << "Connection lost.\n";
            return;
        }

        if (reply.type == MsgType::ErrorReply)
        {
            std::cout << "Server error: " << messageText(reply) << '\n';
            return;
        }

        if (reply.type != MsgType::RecordReply)
        {
            std::cout << "Unexpected server reply.\n";
            return;
        }

        if (!reply.found)
        {
            std::cout << "Server: " << messageText(reply) << '\n';
            return;
        }

        std::cout << "Record received from the server (locked for modification):\n";
        printEmployee(reply.rec);

        const std::string oldName = employeeName(reply.rec);
        const std::string newName = trim(promptLine("New name [" + oldName + "]: "));
        if (!newName.empty())
            setEmployeeName(reply.rec, newName);

        const std::string oldHours = hoursToString(reply.rec.hours);
        const std::string hoursText =
            trim(promptLine("New hours [" + oldHours + "]: "));

        if (!hoursText.empty())
        {
            try
            {
                size_t used = 0;
                const double hours = std::stod(hoursText, &used);
                if (used != hoursText.size() || hours < 0.0)
                    throw std::runtime_error("invalid hours");
                reply.rec.hours = hours;
            }
            catch (...)
            {
                std::cout << "Invalid hours; the old value is kept.\n";
            }
        }

        const std::string confirmation =
            trim(promptLine("Send changes to the server? (y/n) [y]: "));

        if (confirmation == "n" || confirmation == "no")
        {
            std::cout << "Changes were not sent.\n";
        }
        else
        {
            PipeMessage update;
            update.type = MsgType::UpdateRecord;
            update.key = key;
            update.rec = reply.rec;

            if (!sendRequest(connection, update))
            {
                std::cout << "Connection lost.\n";
                return;
            }

            PipeMessage acknowledgement;
            if (!receiveReply(connection, acknowledgement))
            {
                std::cout << "Connection lost.\n";
                return;
            }

            std::cout << "Server: " << messageText(acknowledgement) << '\n';
        }

        promptLine("Press Enter to release the record...");
        releaseRecord(connection);
    }

    void disconnect(Connection& connection)
    {
        PipeMessage request;
        request.type = MsgType::Disconnect;

        if (connection.sendAll(&request, sizeof(request)))
        {
            PipeMessage reply;
            if (connection.recvAll(&reply, sizeof(reply)))
                std::cout << "Server: " << messageText(reply) << '\n';
        }

        connection.close();
    }
}

int main(int argc, char** argv)
{
    SetConsoleTitleA("Employee file client");

    ClientConfig config;
    bool specified = false;

    if (!parseArguments(argc, argv, config, specified))
    {
        printUsage(argv[0]);
        return 1;
    }

    std::cout << "=== Employee file client ===\n";

    if (!specified)
    {
        std::cout << "Transport:\n"
                  << "  1. Named pipe\n"
                  << "  2. TCP socket\n";
        const int choice = promptInt("Choose [1]: ", 1);
        config.useTcp = choice == 2;

        if (config.useTcp)
        {
            config.tcpHost = trim(promptLine("Server host or IP [127.0.0.1]: "));
            if (config.tcpHost.empty())
                config.tcpHost = "127.0.0.1";
            config.tcpPort = promptInt("TCP port [5555]: ", 5555);
        }
        else
        {
            config.pipeServer =
                trim(promptLine("Server host or IP (empty for local): "));
            const std::string name = trim(promptLine("Pipe name [EmployeePipe]: "));
            if (!name.empty())
                config.pipeName = name;
        }
    }

    if (config.useTcp && (config.tcpPort < 1 || config.tcpPort > 65535))
    {
        std::cerr << "Invalid TCP port.\n";
        return 1;
    }

    std::string error;
    Connection connection;

    if (config.useTcp)
    {
        std::string winsockError;
        if (!startupWinsock(winsockError))
        {
            std::cerr << winsockError << '\n';
            return 1;
        }

        std::cout << "Connecting to " << config.tcpHost << ":"
                  << config.tcpPort << "...\n";
        connection = connectTcpWithRetry(config.tcpHost, config.tcpPort, 30000, error);
    }
    else
    {
        const std::string fullPipePath =
            remotePipePath(config.pipeServer, config.pipeName);
        std::cout << "Connecting to " << fullPipePath << "...\n";
        connection = connectPipe(fullPipePath, 30000, error);
    }

    if (!connection.isValid())
    {
        std::cerr << error << '\n';
        if (config.useTcp)
            shutdownWinsock();
        return 1;
    }

    std::cout << "Connected to the server.\n";

    while (true)
    {
        std::cout << "\n1. Modify a record\n"
                  << "2. Read a record\n"
                  << "0. Exit\n";

        const std::string choice = trim(promptLine("Choose: "));

        if (choice == "0" || choice == "exit" || choice == "quit" || choice == "q")
            break;

        if (choice == "1")
        {
            modifyRecord(connection);
        }
        else if (choice == "2")
        {
            readRecord(connection);
        }
        else if (choice.empty() && std::cin.eof())
        {
            break;
        }
        else
        {
            std::cout << "Unknown command.\n";
        }
    }

    disconnect(connection);

    if (config.useTcp)
        shutdownWinsock();

    return 0;
}
