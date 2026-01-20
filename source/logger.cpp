#include "logger.h"

#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <mutex>
#include <vector>

namespace Logging
{
    namespace
    {
        std::mutex gMutex;
        HANDLE gLogFile = INVALID_HANDLE_VALUE;
        bool gInitialized = false;
        Level gCurrentLevel = Level::Info;
        std::filesystem::path gLogPath;

        std::wstring_view LevelToStringInternal(Level level)
        {
            switch (level)
            {
            case Level::Debug:
                return L"DEBUG";
            case Level::Info:
                return L"INFO";
            case Level::Warning:
                return L"WARN";
            case Level::Error:
                return L"ERROR";
            default:
                return L"INFO";
            }
        }

        std::wstring BuildPrefix(Level level)
        {
            SYSTEMTIME st{};
            GetLocalTime(&st);

            wchar_t buffer[64] = {};
            swprintf_s(buffer, L"%04u-%02u-%02u %02u:%02u:%02u.%03u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

            std::wstring prefix;
            prefix.reserve(48);
            prefix.append(L"[");
            prefix.append(buffer);
            prefix.append(L"] [");
            prefix.append(LevelToStringInternal(level));
            prefix.append(L"] ");
            return prefix;
        }

        void WriteLineUnlocked(std::wstring_view line)
        {
            if (gLogFile == INVALID_HANDLE_VALUE)
                return;

            if (line.empty())
                return;

            int requiredSize = WideCharToMultiByte(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), nullptr, 0, nullptr, nullptr);
            if (requiredSize <= 0)
                return;

            std::vector<char> utf8(static_cast<size_t>(requiredSize));
            if (WideCharToMultiByte(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), utf8.data(), requiredSize, nullptr, nullptr) <= 0)
                return;

            DWORD bytesToWrite = static_cast<DWORD>(utf8.size());
            DWORD bytesWritten = 0;
            WriteFile(gLogFile, utf8.data(), bytesToWrite, &bytesWritten, nullptr);
        }

        Level LevelFromString(std::wstring_view levelName)
        {
            std::wstring lower(levelName.begin(), levelName.end());
            std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);

            // Allow disabling logging via "off" or "0"
            if (lower == L"off" || lower == L"none" || lower == L"0")
                return Level::Off;

            if (lower == L"debug" || lower == L"1")
                return Level::Debug;
            if (lower == L"info" || lower == L"2")
                return Level::Info;
            if (lower == L"warn" || lower == L"warning" || lower == L"3")
                return Level::Warning;
            if (lower == L"error" || lower == L"err" || lower == L"4")
                return Level::Error;

            // Default
            return Level::Info;
        }

    }

    void Initialize(const std::filesystem::path& moduleDirectory)
    {
        std::lock_guard lock(gMutex);
        if (gInitialized)
            return;

        // If logging is disabled, do not create any log file
        if (gCurrentLevel == Level::Off)
        {
            gLogFile = INVALID_HANDLE_VALUE;
            gInitialized = false;
            return;
        }

        if (!moduleDirectory.empty())
        {
            gLogPath = moduleDirectory / L"COMP.log";
        }
        else
        {
            wchar_t modulePathBuffer[MAX_PATH] = {};
            if (GetModuleFileNameW(nullptr, modulePathBuffer, MAX_PATH) > 0)
            {
                std::filesystem::path modulePath(modulePathBuffer);
                gLogPath = modulePath.parent_path() / L"COMP.log";
            }
        }

        gLogFile = CreateFileW(
            gLogPath.c_str(),
            GENERIC_WRITE,                     // allow writing
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            CREATE_ALWAYS,                     // <-- always recreate file
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
        if (gLogFile != INVALID_HANDLE_VALUE)
        {
            gInitialized = true;

            const std::wstring header = L"=== COMP ASI Loader logging started ===\r\n";
            WriteLineUnlocked(header);
        }
    }

    void Shutdown()
    {
        std::lock_guard lock(gMutex);
        if (gLogFile != INVALID_HANDLE_VALUE)
        {
            const std::wstring footer = L"=== COMP ASI Loader logging finished ===\r\n";
            WriteLineUnlocked(footer);
            CloseHandle(gLogFile);
            gLogFile = INVALID_HANDLE_VALUE;
        }
        gInitialized = false;
    }

    void SetLevel(Level level)
    {
        std::lock_guard lock(gMutex);
        gCurrentLevel = level;
    }

    Level SetLevelFromString(std::wstring_view levelName)
    {
        Level parsedLevel = LevelFromString(levelName);
        SetLevel(parsedLevel);
        return parsedLevel;
    }

    Level GetLevel()
    {
        std::lock_guard lock(gMutex);
        return gCurrentLevel;
    }

    std::wstring_view ToString(Level level)
    {
        return LevelToStringInternal(level);
    }

    std::filesystem::path GetLogFilePath()
    {
        std::lock_guard lock(gMutex);
        return gLogPath;
    }

    void Log(Level level, std::wstring_view message)
    {
        Level currentLevel = GetLevel();

        // Completely disable logging when level is Off
        if (currentLevel == Level::Off)
            return;

        if (static_cast<int>(level) < static_cast<int>(currentLevel))
            return;

        std::wstring line = BuildPrefix(level);
        line.append(message);
        line.append(L"\r\n");

        OutputDebugStringW(line.c_str());

        std::lock_guard lock(gMutex);
        WriteLineUnlocked(line);
    }

    void Log(Level level, const std::wstring& message)
    {
        Log(level, std::wstring_view(message));
    }

    bool IsInitialized()
    {
        std::lock_guard lock(gMutex);
        return gInitialized;
    }
}
