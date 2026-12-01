#include "common.h"
#include "transport.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

class EmployeeStore
{
public:
    bool create(const std::string& path,
                const std::vector<employee>& records,
                std::string& error)
    {
        if (!createEmployeeFile(path, records))
        {
            error = "Cannot create file \"" + path + "\"";
            return false;
        }

        file_.open(path, std::ios::binary | std::ios::in | std::ios::out);
        if (!file_)
        {
            error = "Cannot reopen file \"" + path + "\"";
            return false;
        }

        records_ = records;
        path_ = path;
        index_.clear();
        for (int i = 0; i < static_cast<int>(records_.size()); ++i)
            index_[records_[i].num] = i;

        return true;
    }

    bool findIndex(int key, int& index) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = index_.find(key);
        if (it == index_.end())
            return false;
        index = it->second;
        return true;
    }

    bool readAt(int index, employee& record)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (index < 0 || index >= static_cast<int>(records_.size()))
            return false;

        file_.clear();
        file_.seekg(static_cast<std::streamoff>(index) *
                    static_cast<std::streamoff>(sizeof(employee)));
        if (!file_.read(reinterpret_cast<char*>(&record),
                        static_cast<std::streamsize>(sizeof(employee))))
        {
            return false;
        }
        return true;
    }

    bool writeAt(int index, const employee& record)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (index < 0 || index >= static_cast<int>(records_.size()))
            return false;

        file_.clear();
        file_.seekp(static_cast<std::streamoff>(index) *
                    static_cast<std::streamoff>(sizeof(employee)));
        file_.write(reinterpret_cast<const char*>(&record),
                    static_cast<std::streamsize>(sizeof(employee)));
        file_.flush();
        if (!file_)
            return false;

        records_[index] = record;
        return true;
    }

    std::vector<employee> snapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return records_;
    }

    const std::string& path() const
    {
        return path_;
    }

private:
    mutable std::mutex mutex_;
    std::fstream file_;
    std::vector<employee> records_;
    std::map<int, int> index_;
    std::string path_;
};

class RecordLockManager
{
public:
    void acquireRead(int key)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        Entry& entry = entries_[key];
        entry.cv.wait(lock, [&entry]
        {
            return !entry.writer && entry.waitingWriters == 0;
        });
        ++entry.readers;
    }

    void releaseRead(int key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(key);
        if (it == entries_.end())
            return;
        if (it->second.readers > 0)
            --it->second.readers;
        it->second.cv.notify_all();
    }

    void acquireWrite(int key)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        Entry& entry = entries_[key];
        ++entry.waitingWriters;
        entry.cv.wait(lock, [&entry]
        {
            return !entry.writer && entry.readers == 0;
        });
        --entry.waitingWriters;
        entry.writer = true;
    }

    void releaseWrite(int key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(key);
        if (it == entries_.end())
            return;
        it->second.writer = false;
        it->second.cv.notify_all();
    }

private:
    struct Entry
    {
        int readers = 0;
        bool writer = false;
        int waitingWriters = 0;
        std::condition_variable cv;
    };

    std::mutex mutex_;
    std::map<int, Entry> entries_;
};

namespace
{
    std::mutex g_logMutex;

    void logLine(const std::string& text)
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        std::cout << text << std::endl;
    }

    void sendMessage(Connection& connection, const PipeMessage& message)
    {
        connection.sendAll(&message, sizeof(message));
    }

    void sendError(Connection& connection, const std::string& text)
    {
        PipeMessage message;
        message.type = MsgType::ErrorReply;
        setMessageText(message, text);
        sendMessage(connection, message);
    }

    void sendOk(Connection& connection, const std::string& text)
    {
        PipeMessage message;
        message.type = MsgType::OkReply;
        setMessageText(message, text);
        sendMessage(connection, message);
    }

    void sendRecord(Connection& connection,
                    int key,
                    const employee* record,
                    const std::string& text)
    {
        PipeMessage message;
        message.type = MsgType::RecordReply;
        message.key = key;
        message.found = record != nullptr ? 1 : 0;
        if (record != nullptr)
            message.rec = *record;
        setMessageText(message, text);
        sendMessage(connection, message);
    }

    std::string executableDirectory()
    {
        char buffer[MAX_PATH]{};
        const DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
        if (length == 0 || length >= MAX_PATH)
            return ".";

        std::string path(buffer, length);
        const size_t slash = path.find_last_of("\\/");
        return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
    }

    bool launchLocalClient(const std::string& clientPath,
                           const std::string& arguments,
                           std::string& error)
    {
        std::string commandLine = "\"" + clientPath + "\" " + arguments;
        std::vector<char> mutableLine(commandLine.begin(), commandLine.end());
        mutableLine.push_back('\0');

        STARTUPINFOA startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};

        if (!CreateProcessA(
                clientPath.c_str(),
                mutableLine.data(),
                nullptr,
                nullptr,
                FALSE,
                CREATE_NEW_CONSOLE,
                nullptr,
                nullptr,
                &startup,
                &process))
        {
            error = "Cannot start \"" + clientPath + "\" (error " +
                    std::to_string(GetLastError()) + ")";
            return false;
        }

        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return true;
    }
}

void handleClient(int clientId,
                  Connection connection,
                  EmployeeStore& store,
                  RecordLockManager& locks)
{
    enum class HeldLock { None, Read, Write };

    HeldLock held = HeldLock::None;
    int heldKey = 0;

    auto releaseHeld = [&]()
    {
        if (held == HeldLock::Read)
            locks.releaseRead(heldKey);
        else if (held == HeldLock::Write)
            locks.releaseWrite(heldKey);
        held = HeldLock::None;
        heldKey = 0;
    };

    const std::string prefix = "Client " + std::to_string(clientId);
    logLine(prefix + " connected");

    while (true)
    {
        PipeMessage request;
        if (!connection.recvAll(&request, sizeof(request)))
        {
            logLine(prefix + " disconnected");
            break;
        }

        if (held != HeldLock::None &&
            request.type != MsgType::UpdateRecord &&
            request.type != MsgType::ReleaseRecord &&
            request.type != MsgType::Disconnect)
        {
            sendError(connection, "A record is already locked; release it first.");
            continue;
        }

        switch (request.type)
        {
        case MsgType::ReadRequest:
        {
            int index = -1;
            if (!store.findIndex(request.key, index))
            {
                logLine(prefix + " READ key=" + std::to_string(request.key) +
                        " (not found)");
                sendRecord(connection, request.key, nullptr, "Record not found");
                break;
            }

            logLine(prefix + " requests READ key=" + std::to_string(request.key));
            locks.acquireRead(request.key);
            logLine(prefix + " got a shared lock on key=" +
                    std::to_string(request.key));
            held = HeldLock::Read;
            heldKey = request.key;

            employee record{};
            if (!store.readAt(index, record))
            {
                releaseHeld();
                sendError(connection, "Cannot read the record from the file.");
                break;
            }

            sendRecord(connection, request.key, &record, "Record read");
            break;
        }

        case MsgType::WriteRequest:
        {
            int index = -1;
            if (!store.findIndex(request.key, index))
            {
                logLine(prefix + " WRITE key=" + std::to_string(request.key) +
                        " (not found)");
                sendRecord(connection, request.key, nullptr, "Record not found");
                break;
            }

            logLine(prefix + " requests WRITE key=" + std::to_string(request.key));
            locks.acquireWrite(request.key);
            logLine(prefix + " got an exclusive lock on key=" +
                    std::to_string(request.key));
            held = HeldLock::Write;
            heldKey = request.key;

            employee record{};
            if (!store.readAt(index, record))
            {
                releaseHeld();
                sendError(connection, "Cannot read the record from the file.");
                break;
            }

            sendRecord(connection, request.key, &record, "Record locked for modification");
            break;
        }

        case MsgType::UpdateRecord:
        {
            if (held != HeldLock::Write || heldKey != request.key)
            {
                sendError(connection, "The record is not locked for modification.");
                break;
            }

            int index = -1;
            if (!store.findIndex(heldKey, index))
            {
                sendError(connection, "Record not found.");
                break;
            }

            employee updated = request.rec;
            updated.num = heldKey;
            setEmployeeName(updated, employeeName(updated));

            if (!store.writeAt(index, updated))
            {
                sendError(connection, "Cannot write the record to the file.");
                break;
            }

            logLine(prefix + " UPDATE key=" + std::to_string(heldKey) +
                    " name=\"" + employeeName(updated) + "\" hours=" +
                    hoursToString(updated.hours));
            sendOk(connection, "Record updated");
            break;
        }

        case MsgType::ReleaseRecord:
        {
            releaseHeld();
            logLine(prefix + " released the record");
            sendOk(connection, "Access released");
            break;
        }

        case MsgType::Disconnect:
        {
            releaseHeld();
            PipeMessage bye;
            bye.type = MsgType::ByeReply;
            setMessageText(bye, "Goodbye");
            sendMessage(connection, bye);
            logLine(prefix + " finished");
            return;
        }

        default:
            sendError(connection, "Unknown request.");
            break;
        }
    }

    releaseHeld();
}

int main(int argc, char** argv)
{
    SetConsoleTitleA("Employee file server");

    bool useTcp = false;
    bool transportChosen = false;
    std::string pipeName = "EmployeePipe";
    int tcpPort = 5555;
    int clientsFromArgs = 0;

    for (int i = 1; i < argc; ++i)
    {
        const std::string argument = argv[i];

        if (argument == "--pipe" && i + 1 < argc)
        {
            useTcp = false;
            transportChosen = true;
            pipeName = argv[++i];
        }
        else if (argument == "--tcp" && i + 1 < argc)
        {
            useTcp = true;
            transportChosen = true;
            try
            {
                tcpPort = std::stoi(argv[++i]);
            }
            catch (...)
            {
                std::cerr << "Invalid TCP port.\n";
                return 1;
            }
        }
        else if (argument == "--clients" && i + 1 < argc)
        {
            try
            {
                clientsFromArgs = std::stoi(argv[++i]);
            }
            catch (...)
            {
                clientsFromArgs = 0;
            }
        }
    }

    std::cout << "=== Employee file server ===\n";

    if (!transportChosen)
    {
        std::cout << "Transport:\n"
                  << "  1. Named pipe (local or remote through SMB)\n"
                  << "  2. TCP socket (different machines / virtual machines)\n";
        const int choice = promptInt("Choose [1]: ", 1);
        useTcp = choice == 2;

        if (useTcp)
        {
            tcpPort = promptInt("TCP port [5555]: ", 5555);
        }
        else
        {
            const std::string value = trim(promptLine("Pipe name [EmployeePipe]: "));
            if (!value.empty())
                pipeName = value;
        }
    }

    if (useTcp && (tcpPort < 1 || tcpPort > 65535))
    {
        std::cerr << "Invalid TCP port.\n";
        return 1;
    }

    std::string winsockError;
    if (useTcp && !startupWinsock(winsockError))
    {
        std::cerr << winsockError << '\n';
        return 1;
    }

    std::cout << "\n--- Creating the binary file ---\n";
    std::string filePath = trim(promptLine("File name [employees.bin]: "));
    if (filePath.empty())
        filePath = "employees.bin";

    int recordCount = promptInt("Number of employees: ", 0);
    while (recordCount <= 0)
    {
        std::cout << "The number of employees must be positive.\n";
        recordCount = promptInt("Number of employees: ", 0);
    }

    std::vector<employee> records;
    std::map<int, bool> usedIds;

    for (int i = 0; i < recordCount; ++i)
    {
        std::cout << "Employee " << i + 1 << ":\n";

        int id = 0;
        while (true)
        {
            id = promptInt("  ID: ", 0);
            if (id <= 0)
            {
                std::cout << "  ID must be positive.\n";
                continue;
            }
            if (usedIds.count(id) != 0)
            {
                std::cout << "  This ID already exists.\n";
                continue;
            }
            break;
        }

        std::string name;
        while (true)
        {
            name = trim(promptLine("  Name (up to 9 characters): "));
            if (!name.empty())
                break;
            std::cout << "  Name cannot be empty.\n";
        }

        double hours = -1.0;
        while (hours < 0.0)
        {
            hours = promptDouble("  Hours: ", -1.0);
            if (hours < 0.0)
                std::cout << "  Hours cannot be negative.\n";
        }

        employee record{};
        record.num = id;
        setEmployeeName(record, name);
        record.hours = hours;
        records.push_back(record);
        usedIds[id] = true;
    }

    EmployeeStore store;
    std::string error;
    if (!store.create(filePath, records, error))
    {
        std::cerr << error << '\n';
        if (useTcp)
            shutdownWinsock();
        return 1;
    }

    std::cout << "\nCreated file \"" << store.path() << "\":\n";
    printAll(store.snapshot());

    std::cout << "\nClient source:\n"
              << "  1. Wait for clients over the network\n"
              << "  2. Launch local Client.exe processes\n";
    const int source = promptInt("Choose [1]: ", 1);

    int clientCount = clientsFromArgs;
    if (clientCount <= 0)
        clientCount = promptInt("Number of clients [1]: ", 1);
    if (clientCount < 1)
        clientCount = 1;

    if (source == 2)
    {
        const std::string defaultClient = executableDirectory() + "\\Client.exe";
        std::string clientPath = trim(promptLine("Client.exe path [" + defaultClient + "]: "));
        if (clientPath.empty())
            clientPath = defaultClient;

        const std::string arguments = useTcp
            ? "--tcp 127.0.0.1 " + std::to_string(tcpPort)
            : "--pipe \"" + pipeName + "\" local";

        int launched = 0;
        for (int i = 0; i < clientCount; ++i)
        {
            if (!launchLocalClient(clientPath, arguments, error))
            {
                std::cerr << error << '\n';
                break;
            }
            ++launched;
            std::cout << "Local client " << i + 1 << " started.\n";
        }

        if (launched != clientCount)
        {
            std::cerr << "Only " << launched << " of " << clientCount
                      << " clients were started.\n";
            clientCount = launched;
        }
    }

    std::vector<std::thread> workers;
    RecordLockManager locks;

    if (useTcp)
    {
        SOCKET listener = createTcpListener(tcpPort, error);
        if (listener == INVALID_SOCKET)
        {
            std::cerr << error << '\n';
            return 1;
        }

        std::cout << "\nListening on TCP port " << tcpPort
                  << ", waiting for " << clientCount << " client(s).\n";

        for (int i = 0; i < clientCount; ++i)
        {
            sockaddr_in address{};
            int addressLength = sizeof(address);
            SOCKET clientSocket = accept(
                listener,
                reinterpret_cast<sockaddr*>(&address),
                &addressLength);

            if (clientSocket == INVALID_SOCKET)
            {
                std::cerr << "accept failed: " << WSAGetLastError() << '\n';
                break;
            }

            char addressText[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, &address.sin_addr, addressText, sizeof(addressText));
            logLine("TCP client " + std::to_string(i + 1) + " accepted from " +
                    addressText + ":" + std::to_string(ntohs(address.sin_port)));

            workers.emplace_back(
                handleClient,
                i + 1,
                Connection::fromSocket(clientSocket),
                std::ref(store),
                std::ref(locks));
        }

        closesocket(listener);
    }
    else
    {
        const std::string fullPipePath = localPipePath(pipeName);
        std::cout << "\nNamed pipe: " << fullPipePath
                  << ", waiting for " << clientCount << " client(s).\n";

        for (int i = 0; i < clientCount; ++i)
        {
            logLine("Waiting for client " + std::to_string(i + 1) + "...");

            Connection connection;
            if (!acceptPipeClient(fullPipePath, connection, error))
            {
                std::cerr << error << '\n';
                break;
            }

            logLine("Named-pipe client " + std::to_string(i + 1) + " accepted.");

            workers.emplace_back(
                handleClient,
                i + 1,
                std::move(connection),
                std::ref(store),
                std::ref(locks));
        }
    }

    for (std::thread& worker : workers)
    {
        if (worker.joinable())
            worker.join();
    }

    std::cout << "\nAll clients finished.\n";
    std::cout << "--- Modified file \"" << store.path() << "\" ---\n";
    printAll(store.snapshot());

    while (true)
    {
        std::string command;
        std::cout << "\nServer command (show - print file, exit - stop): " << std::flush;
        if (!std::getline(std::cin, command))
            break;

        command = trim(command);
        if (command == "exit" || command == "quit" || command == "q")
            break;
        if (command == "show" || command == "print")
        {
            printAll(store.snapshot());
            continue;
        }
        if (!command.empty())
            std::cout << "Unknown command.\n";
    }

    if (useTcp)
        shutdownWinsock();

    return 0;
}
