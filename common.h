#pragma once

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

struct employee
{
    int    num;
    char   name[10];
    double hours;
};

static_assert(sizeof(employee) == 24, "unexpected employee structure layout");

constexpr int kNameSize = 10;
constexpr int kTextSize = 160;

enum class MsgType : int
{
    ReadRequest = 1,
    WriteRequest,
    UpdateRecord,
    ReleaseRecord,
    Disconnect,

    RecordReply,
    OkReply,
    ErrorReply,
    ByeReply
};

struct PipeMessage
{
    MsgType type = MsgType::ErrorReply;
    int     key = 0;
    int     found = 0;
    employee rec{};
    char    text[kTextSize]{};
};

inline void setMessageText(PipeMessage& message, const std::string& text)
{
    const size_t count = std::min(text.size(), sizeof(message.text) - 1);
    std::memcpy(message.text, text.data(), count);
    message.text[count] = '\0';
}

inline std::string messageText(const PipeMessage& message)
{
    size_t length = 0;
    while (length < sizeof(message.text) && message.text[length] != '\0')
        ++length;
    return std::string(message.text, length);
}

inline std::string employeeName(const employee& record)
{
    size_t length = 0;
    while (length < sizeof(record.name) && record.name[length] != '\0')
        ++length;
    return std::string(record.name, length);
}

inline void setEmployeeName(employee& record, const std::string& name)
{
    std::memset(record.name, 0, sizeof(record.name));
    const size_t count = std::min(name.size(), sizeof(record.name) - 1);
    std::memcpy(record.name, name.data(), count);
}

inline std::string trim(const std::string& value)
{
    const size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return std::string();
    const size_t last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

inline bool readLine(const std::string& prompt, std::string& value)
{
    std::cout << prompt << std::flush;
    if (!std::getline(std::cin, value))
        return false;
    if (!value.empty() && value.back() == '\r')
        value.pop_back();
    return true;
}

inline std::string promptLine(const std::string& prompt)
{
    std::string value;
    readLine(prompt, value);
    return value;
}

inline int promptInt(const std::string& prompt, int defaultValue)
{
    while (true)
    {
        const std::string value = trim(promptLine(prompt));
        if (value.empty())
            return defaultValue;

        try
        {
            size_t used = 0;
            const int number = std::stoi(value, &used);
            if (used == value.size())
                return number;
        }
        catch (...)
        {
        }

        std::cout << "Invalid number, try again.\n";
    }
}

inline double promptDouble(const std::string& prompt, double defaultValue)
{
    while (true)
    {
        const std::string value = trim(promptLine(prompt));
        if (value.empty())
            return defaultValue;

        try
        {
            size_t used = 0;
            const double number = std::stod(value, &used);
            if (used == value.size())
                return number;
        }
        catch (...)
        {
        }

        std::cout << "Invalid number, try again.\n";
    }
}

inline std::string hoursToString(double hours)
{
    std::ostringstream stream;
    stream << hours;
    return stream.str();
}

inline void printEmployee(const employee& record)
{
    std::cout << "  ID:    " << record.num << '\n'
              << "  Name:  " << employeeName(record) << '\n'
              << "  Hours: " << record.hours << '\n';
}

inline void printAll(const std::vector<employee>& records)
{
    std::cout << "  " << std::left << std::setw(8) << "ID"
              << std::setw(14) << "Name" << "Hours\n";
    std::cout << "  " << std::string(34, '-') << '\n';

    for (const employee& record : records)
    {
        std::cout << "  " << std::left << std::setw(8) << record.num
                  << std::setw(14) << employeeName(record)
                  << record.hours << '\n';
    }

    std::cout << std::right;
}

inline bool createEmployeeFile(const std::string& path,
                               const std::vector<employee>& records)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file)
        return false;

    for (const employee& record : records)
    {
        file.write(reinterpret_cast<const char*>(&record),
                   static_cast<std::streamsize>(sizeof(employee)));
    }

    return file.good();
}
