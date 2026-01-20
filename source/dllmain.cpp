#include "dllmain.h"
#include "exception.hpp"
#include "logger.h"
#include "miniz.h"
#include <initguid.h>
#include <filesystem>
#include <shared_mutex>
#include <variant>
#include <fstream>
#include <memory>
#include <map>
#include <set>
#include <unordered_set>
#include <unordered_map>
#include <algorithm>
#include <iomanip>
#include <limits>
#include <cwchar>
#include <cwctype>
#include <FunctionHookMinHook.hpp>
#include <shellapi.h>
#include <process.h>    
#pragma comment(lib, "delayimp")
#define _WIDEN(x) L ## x
#define WIDEN(x) _WIDEN(x)
#define ws_UpdateUrl WIDEN(rsc_UpdateUrl)
LPCWSTR szFooter = L"<a href=\"" ws_UpdateUrl "\">" ws_UpdateUrl "</a>";
constexpr auto DEFAULT_BUTTON = 1000;
#define IDI_CUSTOM_ICON 102
#define NOMINMAX

#if !X64
#include <d3d8to9\source\d3d8to9.hpp>
extern "C" Direct3D8* WINAPI Direct3DCreate8(UINT SDKVersion);
#endif


int g_HookMode = 0;

// from vorbis_exports.cpp
extern "C" {
    // We must DEFINE these variables here so the linker can find them.
    // Removed 'extern' and added '= nullptr'.
    void* __ov_open_callbacks = nullptr;
    void* __ov_clear = nullptr;
    void* __ov_time_total = nullptr;
    void* __ov_time_tell = nullptr;
    void* __ov_read = nullptr;
    void* __ov_info = nullptr;
    void* __ov_time_seek = nullptr;
    void* __ov_time_seek_page = nullptr;
}

// 1) MemoryModule – Embedded vorbis logic
static void SetupVorbisExports()
{
#if !X64
    __ov_open_callbacks = vorbisfile.ov_open_callbacks;
    __ov_clear = vorbisfile.ov_clear;
    __ov_time_total = vorbisfile.ov_time_total;
    __ov_time_tell = vorbisfile.ov_time_tell;
    __ov_read = vorbisfile.ov_read;
    __ov_info = vorbisfile.ov_info;
    __ov_time_seek = vorbisfile.ov_time_seek;
    __ov_time_seek_page = vorbisfile.ov_time_seek_page;
#endif
}

// 2) Silent-style: Chain vorbisFile.dll -> vorbishooked.dll


// Real GetStartupInfo function pointers (Silent-style hooking)
typedef VOID(WINAPI* PFN_GetStartupInfoA_Real)(LPSTARTUPINFOA lpStartupInfo);
typedef VOID(WINAPI* PFN_GetStartupInfoW_Real)(LPSTARTUPINFOW lpStartupInfo);

static PFN_GetStartupInfoA_Real g_RealGetStartupInfoA = nullptr;
static PFN_GetStartupInfoW_Real g_RealGetStartupInfoW = nullptr;

// Make sure we call LoadEverything() only once from GetStartupInfo*
static LONG g_PluginsLoadedFromStartupInfo = 0;

BYTE 					originalCode[5];
BYTE* originalEP = 0;
HINSTANCE				hExecutableInstance_UASIL;

extern "C" IMAGE_DOS_HEADER __ImageBase;
typedef NTSTATUS(NTAPI* LdrAddRefDll_t)(ULONG, HMODULE);



bool WINAPI IsUltimateASILoader()
{
    return true;
}

void* ogMemModule = NULL;
void* WINAPI GetMemoryModule()
{
    return ogMemModule;
}

HMODULE hm;
std::vector<std::wstring> iniPaths;
std::wstring sLoadFromAPI;
std::unordered_map<std::wstring, int> gPluginLoadingOrder;

// Case-insensitive string comparison helper
bool iequals(std::wstring_view s1, std::wstring_view s2)
{
    if (s1.size() != s2.size()) return false;
    return std::equal(s1.begin(), s1.end(), s2.begin(), s2.end(),
        [](wchar_t a, wchar_t b) { return ::towlower(a) == ::towlower(b); });
}

std::filesystem::path lexicallyRelativeCaseIns(const std::filesystem::path& path, const std::filesystem::path& base)
{
    class input_iterator_range
    {
    public:
        input_iterator_range(const std::filesystem::path::const_iterator& first, const std::filesystem::path::const_iterator& last)
            : _first(first)
            , _last(last)
        {
        }
        std::filesystem::path::const_iterator begin() const { return _first; }
        std::filesystem::path::const_iterator end() const { return _last; }
    private:
        std::filesystem::path::const_iterator _first;
        std::filesystem::path::const_iterator _last;
    };

    if (!iequals(path.root_name().wstring(), base.root_name().wstring()) || path.is_absolute() != base.is_absolute() || (!path.has_root_directory() && base.has_root_directory())) {
        return std::filesystem::path();
    }
    std::filesystem::path::const_iterator a = path.begin(), b = base.begin();
    while (a != path.end() && b != base.end() && iequals(a->wstring(), b->wstring())) {
        ++a;
        ++b;
    }
    if (a == path.end() && b == base.end()) {
        return std::filesystem::path(".");
    }
    int count = 0;
    for (const auto& element : input_iterator_range(b, base.end())) {
        if (element != "." && element != "" && element != "..") {
            ++count;
        }
        else if (element == "..") {
            --count;
        }
    }
    if (count < 0) {
        return std::filesystem::path();
    }
    std::filesystem::path result;
    for (int i = 0; i < count; ++i) {
        result /= "..";
    }
    for (const auto& element : input_iterator_range(a, path.end())) {
        result /= element;
    }
    return result;
}

bool FolderExists(auto szPath)
{
    try
    {
        auto path = std::filesystem::path(szPath);
        if (path.is_absolute())
            return std::filesystem::is_directory(path);
        else
            return std::filesystem::is_directory(std::filesystem::path(GetModuleFileNameW(NULL)).parent_path() / path);
    }
    catch (...)
    {
    }

    return false;
}

std::wstring to_wstring(std::string_view cstr)
{
    if (cstr.empty()) return std::wstring();
    auto charsReturned = MultiByteToWideChar(CP_UTF8, 0, cstr.data(), static_cast<int>(cstr.size()), nullptr, 0);
    std::wstring wstr(charsReturned, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, cstr.data(), static_cast<int>(cstr.size()), wstr.data(), charsReturned);
    return wstr;
}

std::wstring SHGetKnownFolderPath(REFKNOWNFOLDERID rfid, DWORD dwFlags, HANDLE hToken)
{
    std::wstring r;
    WCHAR* szSystemPath = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(rfid, dwFlags, hToken, &szSystemPath)))
    {
        r = szSystemPath;
    }
    CoTaskMemFree(szSystemPath);
    return r;
};

std::wstring GetCurrentDirectoryW()
{
    static constexpr auto INITIAL_BUFFER_SIZE = MAX_PATH;
    static constexpr auto MAX_ITERATIONS = 7;
    std::wstring ret;
    auto bufferSize = INITIAL_BUFFER_SIZE;
    for (size_t iterations = 0; iterations < MAX_ITERATIONS; ++iterations)
    {
        ret.resize(bufferSize);
        auto charsReturned = GetCurrentDirectoryW(bufferSize, ret.data());
        if (charsReturned < ret.length())
        {
            ret.resize(charsReturned);
            return ret;
        }
        else
        {
            bufferSize *= 2;
        }
    }
    return L"";
}

std::wstring GetModulePath(HMODULE hModule)
{
    static constexpr auto INITIAL_BUFFER_SIZE = MAX_PATH;
    static constexpr auto MAX_ITERATIONS = 7;
    std::wstring ret;
    auto bufferSize = INITIAL_BUFFER_SIZE;
    for (size_t iterations = 0; iterations < MAX_ITERATIONS; ++iterations)
    {
        ret.resize(bufferSize);
        size_t charsReturned = 0;
        charsReturned = GetModuleFileNameW(hModule, ret.data(), bufferSize);
        if (charsReturned < ret.length())
        {
            ret.resize(charsReturned);
            return ret;
        }
        else
        {
            bufferSize *= 2;
        }
    }
    return std::wstring();
}

std::wstring GetExeModulePath()
{
    std::wstring r = GetModulePath(NULL);
    r = r.substr(0, r.find_last_of(L"/\\") + 1);
    return r;
}

UINT GetPrivateProfileIntW(LPCWSTR lpAppName, LPCWSTR lpKeyName, INT nDefault, const std::vector<std::wstring>& fileNames)
{
    for (const auto& file : fileNames)
    {
        nDefault = GetPrivateProfileIntW(lpAppName, lpKeyName, nDefault, file.c_str());
    }
    return nDefault;
}

std::wstring GetPrivateProfileStringW(LPCWSTR lpAppName, LPCWSTR lpKeyName, LPCWSTR szDefault, const std::vector<std::wstring>& fileNames)
{
    std::wstring ret(szDefault);
    ret.resize(MAX_PATH);
    for (const auto& file : fileNames)
    {
        GetPrivateProfileStringW(lpAppName, lpKeyName, ret.data(), ret.data(), DWORD(ret.size()), file.c_str());
    }
    return ret.data();
}

std::wstring GetSelfName()
{
    const std::wstring moduleFileName = GetModuleFileNameW(hm);
    return moduleFileName.substr(moduleFileName.find_last_of(L"/\\") + 1);
}

std::wstring TrimCopy(std::wstring str)
{
    auto first = str.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return std::wstring();
    auto last = str.find_last_not_of(L" \t\r\n");
    return str.substr(first, last - first + 1);
}

std::wstring ToLowerCopy(std::wstring str)
{
    std::transform(str.begin(), str.end(), str.begin(), ::towlower);
    return str;
}

// Parses [LoadingOrder] section from INI files to prioritize plugins
std::unordered_map<std::wstring, int> ParseLoadingOrder(const std::vector<std::wstring>& fileNames)
{
    std::unordered_map<std::wstring, int> loadingOrder;
    std::vector<wchar_t> buffer(256, L'\0');

    for (const auto& file : fileNames)
    {
        DWORD charsReturned = 0;
        while (true)
        {
            std::fill(buffer.begin(), buffer.end(), L'\0');
            charsReturned = GetPrivateProfileSectionW(L"LoadingOrder", buffer.data(), static_cast<DWORD>(buffer.size()), file.c_str());
            if (charsReturned == buffer.size() - 2)
            {
                buffer.resize(buffer.size() * 2, L'\0');
                continue;
            }
            break;
        }

        if (charsReturned == 0)
            continue;

        const wchar_t* current = buffer.data();
        while (*current != L'\0')
        {
            std::wstring entry(current);
            current += entry.length() + 1;

            auto pos = entry.find(L'=');
            if (pos == std::wstring::npos)
                continue;

            auto key = TrimCopy(entry.substr(0, pos));
            auto valueStr = TrimCopy(entry.substr(pos + 1));
            if (key.empty() || valueStr.empty())
                continue;

            wchar_t* endPtr = nullptr;
            long orderValue = wcstol(valueStr.c_str(), &endPtr, 10);
            if (endPtr == valueStr.c_str())
                continue;

            bool trailingWhitespaceOnly = true;
            for (; endPtr && *endPtr != L'\0'; ++endPtr)
            {
                if (!::iswspace(*endPtr))
                {
                    trailingWhitespaceOnly = false;
                    break;
                }
            }

            if (!trailingWhitespaceOnly)
                continue;

            if (orderValue > (std::numeric_limits<int>::max)())
                orderValue = (std::numeric_limits<int>::max)();
            if (orderValue < (std::numeric_limits<int>::min)())
                orderValue = (std::numeric_limits<int>::min)();

            auto normalizedKey = ToLowerCopy(key);
            loadingOrder[normalizedKey] = static_cast<int>(orderValue);

            if (normalizedKey.length() > 4 && normalizedKey.compare(normalizedKey.length() - 4, 4, L".asi") == 0)
            {
                loadingOrder[normalizedKey.substr(0, normalizedKey.length() - 4)] = static_cast<int>(orderValue);
            }
            else
            {
                loadingOrder[normalizedKey + L".asi"] = static_cast<int>(orderValue);
            }
        }
    }

    return loadingOrder;
}

int GetLoadingOrderForPlugin(const std::wstring& fileName)
{
    if (gPluginLoadingOrder.empty())
        return (std::numeric_limits<int>::max)();

    auto normalized = ToLowerCopy(fileName);
    auto it = gPluginLoadingOrder.find(normalized);
    if (it != gPluginLoadingOrder.end())
        return it->second;

    if (normalized.length() > 4 && normalized.compare(normalized.length() - 4, 4, L".asi") == 0)
    {
        auto base = normalized.substr(0, normalized.length() - 4);
        auto baseIt = gPluginLoadingOrder.find(base);
        if (baseIt != gPluginLoadingOrder.end())
            return baseIt->second;
    }

    return (std::numeric_limits<int>::max)();
}

template<typename T, typename... Args>
void GetSections(T&& h, Args... args)
{
    const std::set< std::string_view, std::less<> > s = { args... };
    size_t dwLoadOffset = (size_t)GetModuleHandle(NULL);
    BYTE* pImageBase = reinterpret_cast<BYTE*>(dwLoadOffset);
    PIMAGE_DOS_HEADER   pDosHeader = reinterpret_cast<PIMAGE_DOS_HEADER>(dwLoadOffset);
    PIMAGE_NT_HEADERS   pNtHeader = reinterpret_cast<PIMAGE_NT_HEADERS>(pImageBase + pDosHeader->e_lfanew);
    PIMAGE_SECTION_HEADER pSection = IMAGE_FIRST_SECTION(pNtHeader);
    for (int iSection = 0; iSection < pNtHeader->FileHeader.NumberOfSections; ++iSection, ++pSection)
    {
        auto pszSectionName = reinterpret_cast<const char*>(pSection->Name);
        if (s.find(pszSectionName) != s.end())
        {
            DWORD dwPhysSize = (pSection->Misc.VirtualSize + 4095) & ~4095;
            std::forward<T>(h)(pSection, dwLoadOffset, dwPhysSize);
        }
    }
}

enum Kernel32ExportsNames
{
    eGetStartupInfoA,
    eGetStartupInfoW,
    eGetModuleHandleA,
    eGetModuleHandleW,
    eGetProcAddress,
    eGetShortPathNameA,
    eFindFirstFileA,
    eFindNextFileA,
    eFindFirstFileW,
    eFindNextFileW,
    eFindFirstFileExA,
    eFindFirstFileExW,
    eLoadLibraryExA,
    eLoadLibraryExW,
    eLoadLibraryA,
    eLoadLibraryW,
    eFreeLibrary,
    eCreateEventA,
    eCreateEventW,
    eGetSystemInfo,
    eInterlockedCompareExchange,
    eSleep,
    eGetSystemTimeAsFileTime,
    eGetCurrentProcessId,
    eGetCommandLineA,
    eGetCommandLineW,
    eAcquireSRWLockExclusive,
    eCreateFileA,
    eCreateFileW,
    eGetFileAttributesA,
    eGetFileAttributesW,
    eGetFileAttributesExA,
    eGetFileAttributesExW,

    Kernel32ExportsNamesCount
};
enum Kernel32ExportsData
{
    IATPtr,
    ProcAddress,

    Kernel32ExportsDataCount
};



size_t Kernel32Data[Kernel32ExportsNamesCount][Kernel32ExportsDataCount];



#if !X64
#define IDR_VORBISF    101
#define IDR_WNDWINI    104

#endif

HMODULE LoadLib(const std::wstring& lpLibFileName);
static LONG OriginalLibraryLoaded = 0;
void LoadOriginalLibrary()
{

    {
        if (_InterlockedCompareExchange(&OriginalLibraryLoaded, 1, 0) != 0) return;

        auto szSelfName = GetSelfName();
        LOG_INFO(L"Resolving original library for " << szSelfName);

#if !X64
        if (iequals(szSelfName, L"vorbisFile.dll"))
        {
            // ALWAYS load the embedded version of vorbis from resources
            HRSRC hResource = FindResource(hm, MAKEINTRESOURCE(IDR_VORBISF), RT_RCDATA);
            if (hResource)
            {
                HGLOBAL hLoadedResource = LoadResource(hm, hResource);
                if (hLoadedResource)
                {
                    LPVOID pLockedResource = LockResource(hLoadedResource);
                    if (pLockedResource)
                    {
                        size_t dwResourceSize = SizeofResource(hm, hResource);
                        if (0 != dwResourceSize)
                        {
                            vorbisfile.LoadOriginalLibrary(
                                ogMemModule = MemoryLoadLibrary((const void*)pLockedResource, dwResourceSize),
                                true);

                            // -> ADD THIS HERE
                            SetupVorbisExports();
                        }
                    }
                }
            }
        }
        else
#endif
        {
            MessageBox(0, TEXT("This library isn't supported."), TEXT("ASI Loader"), MB_ICONERROR);
            ExitProcess(0);
        }

        LOG_INFO(L"Original library setup completed for " << szSelfName);
    }

    if (_InterlockedCompareExchange(&OriginalLibraryLoaded, 1, 0) != 0) return;

    auto szSelfName = GetSelfName();
    LOG_INFO(L"Resolving original library for " << szSelfName);

#if !X64
    if (iequals(szSelfName, L"vorbisFile.dll"))
    {
        // ALWAYS load the embedded version of vorbis from resources
        HRSRC hResource = FindResource(hm, MAKEINTRESOURCE(IDR_VORBISF), RT_RCDATA);
        if (hResource)
        {
            HGLOBAL hLoadedResource = LoadResource(hm, hResource);
            if (hLoadedResource)
            {
                LPVOID pLockedResource = LockResource(hLoadedResource);
                if (pLockedResource)
                {
                    size_t dwResourceSize = SizeofResource(hm, hResource);
                    if (0 != dwResourceSize)
                    {
                        vorbisfile.LoadOriginalLibrary(ogMemModule = MemoryLoadLibrary((const void*)pLockedResource, dwResourceSize), true);
                    }
                }
            }
        }
    }
    else
#endif
    {
        // If DLL name is not 'vorbisFile.dll', show error and exit.
        MessageBox(0, TEXT("This library isn't supported."), TEXT("ASI Loader"), MB_ICONERROR);
        ExitProcess(0);
    }

    LOG_INFO(L"Original library setup completed for " << szSelfName);
}



// Remove folder entries from [LoadingOrder] when the folder no longer exists under given root path



// Choose which INI file should be used for [LoadingOrder] writes
std::wstring GetLoadingOrderIniPath()
{
    // Prefer COMP.ini if present in iniPaths
    for (const auto& path : iniPaths)
    {
        std::filesystem::path p(path);
        std::wstring filename = ToLowerCopy(p.filename().wstring());
        if (filename == L"comp.ini")
            return path;
    }

    // Fallback: first configured ini or COMP.ini in module folder
    if (!iniPaths.empty())
        return iniPaths[0];

    // Last resort – local COMP.ini in current directory
    return L"COMP.ini";
}

void CleanupMissingLoadingOrderFolders(const wchar_t* rootRelativePath, const wchar_t* szSelfPath)
{
    std::wstring loadingIni = GetLoadingOrderIniPath();
    if (loadingIni.empty())
        return;

    std::filesystem::path gameDir(szSelfPath);          // absolute game dir
    std::filesystem::path rootPath = gameDir / rootRelativePath; // e.g. <game>\asi

    std::error_code ec;
    if (!std::filesystem::exists(rootPath, ec))
        return;

    std::vector<wchar_t> buffer(512, L'\0');
    DWORD charsReturned = 0;

    // Read the whole [LoadingOrder] section from selected INI
    while (true)
    {
        std::fill(buffer.begin(), buffer.end(), L'\0');
        charsReturned = GetPrivateProfileSectionW(
            L"LoadingOrder",
            buffer.data(),
            static_cast<DWORD>(buffer.size()),
            loadingIni.c_str()
        );

        if (charsReturned == buffer.size() - 2)
        {
            buffer.resize(buffer.size() * 2, L'\0');
            continue;
        }
        break;
    }

    if (charsReturned == 0)
        return;

    const std::wstring rootNameLower = ToLowerCopy(rootPath.filename().wstring());

    const wchar_t* current = buffer.data();
    while (*current != L'\0')
    {
        std::wstring entry(current);
        current += entry.length() + 1;

        auto pos = entry.find(L'=');
        if (pos == std::wstring::npos)
            continue;

        std::wstring key = TrimCopy(entry.substr(0, pos));
        if (key.empty())
            continue;

        std::wstring keyLower = ToLowerCopy(key);

        // Only treat keys without '.' as folder names (plugin entries like foo.asi are ignored)
        if (keyLower.find(L'.') != std::wstring::npos)
            continue;

        std::filesystem::path candidate;

        // Root folder entry (e.g. "asi") -> check rootPath itself
        if (keyLower == rootNameLower)
            candidate = rootPath;
        else
            candidate = rootPath / keyLower;

        if (!std::filesystem::exists(candidate, ec))
        {
            // Folder no longer exists -> remove its entry from [LoadingOrder]
            WritePrivateProfileStringW(
                L"LoadingOrder",
                key.c_str(),
                nullptr,
                loadingIni.c_str()
            );
            LOG_INFO(L"Removed stale folder from LoadingOrder: " << key);
        }
    }
}


void FindFiles(WIN32_FIND_DATAW* fd)
{
    auto dir = GetCurrentDirectoryW();

    // Resolve current folder name from directory path
    std::filesystem::path dirPath(dir);
    std::wstring folderOriginalName = dirPath.filename().wstring();
    std::wstring folderName = ToLowerCopy(folderOriginalName);

    int folderOrder = (std::numeric_limits<int>::max)();

    // lookup using lowercase
    if (!gPluginLoadingOrder.empty())
    {
        auto it = gPluginLoadingOrder.find(folderName);
        if (it != gPluginLoadingOrder.end())
            folderOrder = it->second;
    }

    // If not present, use default 50 and write it to ini (skip root 'asi')
    if (folderOrder == (std::numeric_limits<int>::max)())
    {
        folderOrder = 50;

        if (!iniPaths.empty() && folderName != L"asi")
        {
            std::wstring loadingIni = GetLoadingOrderIniPath();

            WritePrivateProfileStringW(
                L"LoadingOrder",
                folderOriginalName.c_str(),   // <- Use ORIGINAL case here
                L"50",
                loadingIni.c_str()
            );
            LOG_INFO(L"Added missing folder to LoadingOrder: " << folderOriginalName << L"=50");
        }
    }


    // If folder order is 0, skip all plugins from this folder
    if (folderOrder == 0)
    {
        LOG_INFO(L"Folder disabled by LoadingOrder (0): " << folderName
            << L" – skipping all ASI plugins in this directory");
        return;
    }

    LOG_DEBUG(L"Scanning directory " << dir << L" for ASI plugins");

    struct PluginCandidate
    {
        WIN32_FIND_DATAW data{};
        int order = (std::numeric_limits<int>::max)();
    };

    std::vector<PluginCandidate> candidates;

    HANDLE asiFile = FindFirstFileW(L"*.asi", fd);
    if (asiFile != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (!(fd->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                auto pos = wcslen(fd->cFileName);

                if (pos >= 4 &&
                    fd->cFileName[pos - 4] == '.' &&
                    (fd->cFileName[pos - 3] == 'a' || fd->cFileName[pos - 3] == 'A') &&
                    (fd->cFileName[pos - 2] == 's' || fd->cFileName[pos - 2] == 'S') &&
                    (fd->cFileName[pos - 1] == 'i' || fd->cFileName[pos - 1] == 'I'))
                {
                    PluginCandidate candidate;
                    candidate.data = *fd;

                    // Read per-plugin loading order from [LoadingOrder]
                    int pluginOrder = GetLoadingOrderForPlugin(fd->cFileName);

                    // If plugin has explicit order 0 -> skip only this plugin
                    if (pluginOrder == 0)
                    {
                        // Skip this plugin completely
                        continue;
                    }

                    // If plugin has its own order, use it; otherwise fall back to folder order
                    if (pluginOrder != (std::numeric_limits<int>::max)())
                    {
                        candidate.order = pluginOrder;
                    }
                    else
                    {
                        candidate.order = folderOrder;
                    }

                    candidates.emplace_back(candidate);

                }
            }
        } while (FindNextFileW(asiFile, fd));
        FindClose(asiFile);
    }

    if (candidates.empty())
    {
        LOG_DEBUG(L"No plugins found in directory " << dir);
        return;
    }

    std::stable_sort(candidates.begin(), candidates.end(), [](const PluginCandidate& lhs, const PluginCandidate& rhs)
        {
            return lhs.order > rhs.order;
        });

    LOG_INFO(L"Discovered " << candidates.size() << L" plugin candidates in " << dir);

    auto loadPlugin = [&](const WIN32_FIND_DATAW& data)
        {
            auto path = dir + L'\\' + data.cFileName;

            LOG_DEBUG(L"Attempting to load plugin " << data.cFileName << L" from " << path);

            if (GetModuleHandle(path.c_str()) == NULL)
            {
                auto h = LoadLib(path);
                SetCurrentDirectoryW(dir.c_str()); //in case asi switched it

                if (h == NULL)
                {
                    auto e = GetLastError();
                    LOG_ERROR(L"Failed to load plugin " << data.cFileName << L" (error " << e << L")");
                }
                else
                {
                    LOG_INFO(L"Successfully loaded plugin " << data.cFileName);
                    auto procedure = (void(*)())GetProcAddress(h, "InitializeASI");
                    if (procedure != NULL)
                    {
                        procedure();
                    }
                }
            }
            else
            {
                LOG_DEBUG(L"Plugin already loaded, skipping " << data.cFileName);
            }
        };

    for (const auto& candidate : candidates)
    {
        loadPlugin(candidate.data);
    }
}

// Choose which INI file should be used for [LoadingOrder] writes



void FindPlugins(WIN32_FIND_DATAW fd,
    const wchar_t* szPath,
    const wchar_t* szSelfPath,
    const UINT nWantsToLoadRecursively)
{
    std::error_code ec;

    if (!std::filesystem::exists(szPath, ec))
        return;

    // Try to find ASI in directories inside szPath
    if (nWantsToLoadRecursively)
    {
        constexpr auto perms =
            std::filesystem::directory_options::skip_permission_denied |
            std::filesystem::directory_options::follow_directory_symlink;

        struct FolderCandidate
        {
            std::filesystem::path path;
            int order = 50; // default order for folders
        };

        std::vector<FolderCandidate> folders;

        for (auto& i : std::filesystem::directory_iterator(szPath, perms, ec))
        {
            if (!i.is_directory(ec))
                continue;

            auto entryName = i.path().filename().native();
            if (!entryName.empty() && entryName.front() == L'.')
                continue;

            // Use lowercase key for map, but keep original name for INI
            std::wstring folderOriginalName = i.path().filename().wstring();
            std::wstring folderKey = ToLowerCopy(folderOriginalName);

            if (gPluginLoadingOrder.find(folderKey) == gPluginLoadingOrder.end())
            {
                if (!iniPaths.empty())
                {
                    std::wstring loadingIni = GetLoadingOrderIniPath();

                    WritePrivateProfileStringW(
                        L"LoadingOrder",
                        folderOriginalName.c_str(),   // <- Use ORIGINAL case here
                        L"50",
                        loadingIni.c_str()
                    );
                    LOG_INFO(L"Added missing folder to LoadingOrder: " << folderOriginalName << L"=50");
                }

                // Store normalized key in memory
                gPluginLoadingOrder[folderKey] = 50;
            }

            // Use lowercase key only for lookup
            std::wstring folderName = folderKey;
            int order = 50;

            if (!gPluginLoadingOrder.empty())
            {
                auto it = gPluginLoadingOrder.find(folderName);
                if (it != gPluginLoadingOrder.end())
                    order = it->second;
            }

            // If folder order is 0, skip whole folder
            if (order == 0)
            {
                LOG_INFO(L"Folder disabled by LoadingOrder (0): " << folderName);
                continue;
            }

            FolderCandidate fc;
            fc.path = i.path();
            fc.order = order;
            folders.emplace_back(std::move(fc));
        }

        // Sort folders by LoadingOrder value
        std::stable_sort(folders.begin(), folders.end(),
            [](const FolderCandidate& a, const FolderCandidate& b)
            {
                return a.order > b.order;
            });

        // Scan each folder in sorted order
        for (const auto& folder : folders)
        {
            SetCurrentDirectoryW(szSelfPath);

            if (SetCurrentDirectoryW(folder.path.wstring().c_str()))
                FindFiles(&fd);
        }
    }

    // Try to find ASI only inside szPath, not in directories (e.g. .\asi root)
    SetCurrentDirectoryW(szSelfPath);

    if (SetCurrentDirectoryW(szPath))
        FindFiles(&fd);

    // After all, need to restore current directory to self path
    SetCurrentDirectoryW(szSelfPath);
    // After scanning, synchronize [LoadingOrder] with real folders under this root
    CleanupMissingLoadingOrderFolders(szPath, szSelfPath);
}


void LoadPlugins()
{
    auto oldDir = GetCurrentDirectoryW(); // store the current directory

    auto szSelfPath = GetModuleFileNameW(hm).substr(0, GetModuleFileNameW(hm).find_last_of(L"/\\") + 1);
    SetCurrentDirectoryW(szSelfPath.c_str());

    LOG_INFO(L"LoadPlugins started (working directory: " << szSelfPath << L")");



    auto nWantsToLoadPlugins = GetPrivateProfileIntW(L"globalsets", L"loadplugins", TRUE, iniPaths);
    auto nWantsToLoadFromScriptsOnly = GetPrivateProfileIntW(L"globalsets", L"loadfromscriptsonly", FALSE, iniPaths);
    auto nWantsToLoadRecursively = GetPrivateProfileIntW(L"globalsets", L"loadrecursively", TRUE, iniPaths);
    auto sLoadExtraPlugins = GetPrivateProfileStringW(TEXT("globalsets"), TEXT("loadextraplugins"), TEXT("modloader\\modloader.asi"), iniPaths);

    LOG_INFO(L"Plugin loading configuration: loadplugins=" << nWantsToLoadPlugins
        << L", loadfromscriptsonly=" << nWantsToLoadFromScriptsOnly
        << L", loadrecursively=" << nWantsToLoadRecursively);

    if (nWantsToLoadPlugins)
    {
        gPluginLoadingOrder = ParseLoadingOrder(iniPaths);

        LOG_DEBUG(L"Loading COMP.dll (Compatibility)");
        if (LoadLibraryW(L"COMP.dll") == NULL)
        {
            // --- MODIFIED BLOCK - COMP.dll IS REQUIRED ---
            LOG_DEBUG(L"Loading COMP.dll (Compatibility)");

            // Try to load COMP.dll from the same folder as the loader
            wchar_t compPath[MAX_PATH];
            GetModuleFileNameW(hm, compPath, MAX_PATH); // Get path to vorbisFile.dll (this loader)
            wchar_t* lastSlash = wcsrchr(compPath, L'\\');
            if (lastSlash)
            {
                *(lastSlash + 1) = L'\0'; // Path is now the game folder
                wcscat_s(compPath, L"COMP.dll"); // Append filename
            }
            else
            {
                // Fallback if path fails
                wcscpy_s(compPath, L"COMP.dll");
            }

            if (LoadLibraryW(compPath) == NULL)
            {
                // This IS a critical error.
                LOG_ERROR(L"Could not load COMP.dll! ASI loading will be aborted.");

                MessageBoxW(
                    NULL,
                    L"Library'COMP.dll' is missing.\n\n"
                    L"Ultimate ASI Loader will be aborted",
                    L"COMP (Ultimate ASI Loader) - Critical Error",
                    MB_OK | MB_ICONERROR | MB_SETFOREGROUND
                );

                // Terminate LoadPlugins. No ASI plugins will be loaded.
                ExitProcess(1);
            }
            LOG_DEBUG(L"COMP.dll loaded successfully.");
            // --- END OF MODIFIED BLOCK ---
            LOG_WARNING(L"Could not load COMP.dll. This file is recommended for compatibility checks.");
        }



        WIN32_FIND_DATAW fd{};

        // 1) Scan main game directory (where loader DLL is located)
        SetCurrentDirectoryW(szSelfPath.c_str());
        FindFiles(&fd);

        // 2) Scan .\\asi directory (and optionally its subdirectories if loadrecursively != 0)
        FindPlugins(
            fd,
            L"asi",
            szSelfPath.c_str(),
            nWantsToLoadRecursively);

    }
    else
    {
        gPluginLoadingOrder.clear();
        LOG_INFO(L"Plugin loading disabled by configuration");
    }

    SetCurrentDirectoryW(oldDir.c_str()); // Reset the current directory
    LOG_INFO(L"LoadPlugins finished");
}


#if !X64

// Fast exit function – called from patched game code
static void __cdecl FastExit()
{
    SetErrorMode(0);
    _Exit(0); // exits faster
}

// Install NOPs + CALL FastExit at fixed addresses in GTA SA 1.0
static void InstallFastExitPatch()
{
    auto PatchNops = [](std::uintptr_t address, std::size_t count)
        {
            DWORD oldProtect, oldProtect2;
            if (VirtualProtect(reinterpret_cast<void*>(address), count, PAGE_EXECUTE_READWRITE, &oldProtect))
            {
                std::memset(reinterpret_cast<void*>(address), 0x90, count); // NOPs
                VirtualProtect(reinterpret_cast<void*>(address), count, oldProtect, &oldProtect2);
            }
        };

    // These are absolute addresses in GTA SA EXE
    PatchNops(0x748E6B, 5); // CGame::Shutdown
    PatchNops(0x748E82, 5); // RsEventHandler rsRWTERMINATE
    PatchNops(0x748E75, 5); // CAudioEngine::Shutdown

    // Replace code at 0x748EDF with: CALL FastExit + 2x NOP
    std::uintptr_t addr = 0x748EDF;
    DWORD oldProtect, oldProtect2;
    if (VirtualProtect(reinterpret_cast<void*>(addr), 7, PAGE_EXECUTE_READWRITE, &oldProtect))
    {
        std::uint8_t* p = reinterpret_cast<std::uint8_t*>(addr);

        // CALL rel32
        p[0] = 0xE8;
        std::intptr_t rel = static_cast<std::intptr_t>(
            reinterpret_cast<std::uintptr_t>(&FastExit) - (addr + 5)
            );
        *reinterpret_cast<std::int32_t*>(p + 1) = static_cast<std::int32_t>(rel);

        // Pad remaining bytes with NOPs
        p[5] = 0x90;
        p[6] = 0x90;

        VirtualProtect(reinterpret_cast<void*>(addr), 7, oldProtect, &oldProtect2);
    }
}

#endif // !X64





static LONG LoadedPluginsYet = 0;
void LoadEverything()
{
    LOG_INFO(L"LoadEverything invoked");
    if (_InterlockedCompareExchange(&LoadedPluginsYet, 1, 0) != 0)
    {
        LOG_DEBUG(L"LoadEverything already executed, skipping");
        return;
    }

    LOG_DEBUG(L"Loading original libraries");
    LoadOriginalLibrary();
#if !X64
    InstallFastExitPatch();
    //Direct3D8DisableMaximizedWindowedModeShim();

#endif

    // Unprotect the module NOW (CLEO 4.1.1.30f crash fix)
    auto hExecutableInstance = (size_t)GetModuleHandle(NULL);
    IMAGE_NT_HEADERS* ntHeader = (IMAGE_NT_HEADERS*)(hExecutableInstance + ((IMAGE_DOS_HEADER*)hExecutableInstance)->e_lfanew);
    SIZE_T size = ntHeader->OptionalHeader.SizeOfImage;
    DWORD oldProtect;
    VirtualProtect((VOID*)hExecutableInstance, size, PAGE_EXECUTE_READWRITE, &oldProtect);

    LOG_DEBUG(L"Loading plugins");
    LoadPlugins();
    LOG_INFO(L"LoadEverything completed");
}

void WINAPI CustomGetStartupInfoA(LPSTARTUPINFOA lpStartupInfo)
{
    // Call LoadEverything() only once (first call)
    if (_InterlockedCompareExchange(&g_PluginsLoadedFromStartupInfo, 1, 0) == 0)
    {
        LOG_DEBUG(L"CustomGetStartupInfoA: first call, calling LoadEverything()");
        LoadEverything();
    }

    // Resolve original GetStartupInfoA if needed
    if (!g_RealGetStartupInfoA)
    {
        HMODULE hKernel32 = GetModuleHandleW(L"KERNEL32.DLL");
        if (hKernel32)
            g_RealGetStartupInfoA = reinterpret_cast<PFN_GetStartupInfoA_Real>(
                GetProcAddress(hKernel32, "GetStartupInfoA"));
    }

    if (g_RealGetStartupInfoA)
        g_RealGetStartupInfoA(lpStartupInfo);
}

void WINAPI CustomGetStartupInfoW(LPSTARTUPINFOW lpStartupInfo)
{
    if (_InterlockedCompareExchange(&g_PluginsLoadedFromStartupInfo, 1, 0) == 0)
    {
        LOG_DEBUG(L"CustomGetStartupInfoW: first call, calling LoadEverything()");
        LoadEverything();
    }

    if (!g_RealGetStartupInfoW)
    {
        HMODULE hKernel32 = GetModuleHandleW(L"KERNEL32.DLL");
        if (hKernel32)
            g_RealGetStartupInfoW = reinterpret_cast<PFN_GetStartupInfoW_Real>(
                GetProcAddress(hKernel32, "GetStartupInfoW"));
    }

    if (g_RealGetStartupInfoW)
        g_RealGetStartupInfoW(lpStartupInfo);
}


static void PatchGetStartupInfoIAT()
{
    BYTE* base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    if (!base)
        return;

    IMAGE_DOS_HEADER* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return;

    IMAGE_NT_HEADERS* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return;

    const IMAGE_DATA_DIRECTORY& importsDir =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!importsDir.VirtualAddress || !importsDir.Size)
        return;

    IMAGE_IMPORT_DESCRIPTOR* pImports =
        reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + importsDir.VirtualAddress);

    for (; pImports->Name; ++pImports)
    {
        const char* modName = reinterpret_cast<const char*>(base + pImports->Name);
        if (_stricmp(modName, "KERNEL32.DLL") != 0 &&
            _stricmp(modName, "kernel32.dll") != 0)
        {
            continue;
        }

        IMAGE_THUNK_DATA* pThunkOrig =
            reinterpret_cast<IMAGE_THUNK_DATA*>(base + pImports->OriginalFirstThunk);
        IMAGE_THUNK_DATA* pThunkFirst =
            reinterpret_cast<IMAGE_THUNK_DATA*>(base + pImports->FirstThunk);

        for (; pThunkOrig->u1.AddressOfData; ++pThunkOrig, ++pThunkFirst)
        {
            if (IMAGE_SNAP_BY_ORDINAL(pThunkOrig->u1.Ordinal))
                continue;

            auto* pImport = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
                base + pThunkOrig->u1.AddressOfData);
            const char* name = reinterpret_cast<const char*>(pImport->Name);
            FARPROC* pIATEntry = reinterpret_cast<FARPROC*>(&pThunkFirst->u1.Function);

            if (strcmp(name, "GetStartupInfoA") == 0)
            {
                if (!g_RealGetStartupInfoA)
                {
                    HMODULE hKernel32 = GetModuleHandleW(L"KERNEL32.DLL");
                    if (hKernel32)
                        g_RealGetStartupInfoA = reinterpret_cast<PFN_GetStartupInfoA_Real>(
                            GetProcAddress(hKernel32, "GetStartupInfoA"));
                }

                DWORD oldProtect;
                VirtualProtect(pIATEntry, sizeof(FARPROC), PAGE_EXECUTE_READWRITE, &oldProtect);
                *pIATEntry = reinterpret_cast<FARPROC>(CustomGetStartupInfoA);
                VirtualProtect(pIATEntry, sizeof(FARPROC), oldProtect, &oldProtect);
                LOG_DEBUG(L"Patched IAT entry for GetStartupInfoA");
            }
            else if (strcmp(name, "GetStartupInfoW") == 0)
            {
                if (!g_RealGetStartupInfoW)
                {
                    HMODULE hKernel32 = GetModuleHandleW(L"KERNEL32.DLL");
                    if (hKernel32)
                        g_RealGetStartupInfoW = reinterpret_cast<PFN_GetStartupInfoW_Real>(
                            GetProcAddress(hKernel32, "GetStartupInfoW"));
                }

                DWORD oldProtect;
                VirtualProtect(pIATEntry, sizeof(FARPROC), PAGE_EXECUTE_READWRITE, &oldProtect);
                *pIATEntry = reinterpret_cast<FARPROC>(CustomGetStartupInfoW);
                VirtualProtect(pIATEntry, sizeof(FARPROC), oldProtect, &oldProtect);
                LOG_DEBUG(L"Patched IAT entry for GetStartupInfoW");
            }
        }

        // We only care about KERNEL32.DLL
        break;
    }
}


static LONG RestoredOnce = 0;
void LoadPluginsAndRestoreIAT(uintptr_t retaddr, std::wstring_view calledFrom = L"")
{
    LOG_DEBUG(L"LoadPluginsAndRestoreIAT invoked from " << calledFrom << L" (ret=0x" << std::hex << retaddr << std::dec << L")");
    if (!sLoadFromAPI.empty() && calledFrom != sLoadFromAPI)
    {
        LOG_DEBUG(L"Skipping LoadPluginsAndRestoreIAT because call originated from " << calledFrom);
        return;
    }

    bool calledFromBind = false;

    //steam drm check
    GetSections([&](PIMAGE_SECTION_HEADER pSection, size_t dwLoadOffset, DWORD dwPhysSize)
        {
            auto dwStart = static_cast<uintptr_t>(dwLoadOffset + pSection->VirtualAddress);
            auto dwEnd = dwStart + dwPhysSize;
            if (retaddr >= dwStart && retaddr <= dwEnd)
                calledFromBind = true;
        }, ".bind");

    if (calledFromBind) return;

    if (_InterlockedCompareExchange(&RestoredOnce, 1, 0) != 0) return;

    for (size_t i = 0; i < Kernel32ExportsNamesCount; i++)
    {
        if (Kernel32Data[i][IATPtr] && Kernel32Data[i][ProcAddress])
        {
            auto ptr = (size_t*)Kernel32Data[i][IATPtr];
            DWORD dwProtect[2];
            VirtualProtect(ptr, sizeof(size_t), PAGE_EXECUTE_READWRITE, &dwProtect[0]);
            *ptr = Kernel32Data[i][ProcAddress];
            VirtualProtect(ptr, sizeof(size_t), dwProtect[0], &dwProtect[1]);
        }
    }

    LOG_DEBUG(L"LoadEverything() commented here!");
    LOG_DEBUG(L"LoadPluginsAndRestoreIAT completed");
}

HMODULE LoadLib(const std::wstring& lpLibFileName)
{
    return LoadLibraryW(lpLibFileName.c_str());
}





HMODULE WINAPI CustomGetModuleHandleA(LPCSTR lpModuleName)
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetModuleHandleA");
    return GetModuleHandleA(lpModuleName);
}

HMODULE WINAPI CustomGetModuleHandleW(LPCWSTR lpModuleName)
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetModuleHandleW");
    return GetModuleHandleW(lpModuleName);
}

FARPROC WINAPI CustomGetProcAddress(HMODULE hModule, LPCSTR lpProcName)
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetProcAddress");
    return GetProcAddress(hModule, lpProcName);
}

DWORD WINAPI CustomGetShortPathNameA(LPCSTR lpszLongPath, LPSTR lpszShortPath, DWORD cchBuffer)
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetShortPathNameA");
    return GetShortPathNameA(lpszLongPath, lpszShortPath, cchBuffer);
}

HMODULE WINAPI CustomLoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
{
    LoadOriginalLibrary();
    return LoadLibraryExA(lpLibFileName, hFile, dwFlags);
}

HMODULE WINAPI CustomLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
{
    LoadOriginalLibrary();
    return LoadLibraryExW(lpLibFileName, hFile, dwFlags);
}

HMODULE WINAPI CustomLoadLibraryA(LPCSTR lpLibFileName)
{
    LoadOriginalLibrary();
    return LoadLibraryA(lpLibFileName);
}

HMODULE WINAPI CustomLoadLibraryW(LPCWSTR lpLibFileName)
{
    LoadOriginalLibrary();
    return LoadLibraryW(lpLibFileName);
}

BOOL WINAPI CustomFreeLibrary(HMODULE hLibModule)
{
    if (hLibModule != hm)
        return FreeLibrary(hLibModule);
    else
        return !NULL;
}

HANDLE WINAPI CustomCreateEventA(LPSECURITY_ATTRIBUTES lpEventAttributes, BOOL bManualReset, BOOL bInitialState, LPCSTR lpName)
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"CreateEventA");
    return CreateEventA(lpEventAttributes, bManualReset, bInitialState, lpName);
}

HANDLE WINAPI CustomCreateEventW(LPSECURITY_ATTRIBUTES lpEventAttributes, BOOL bManualReset, BOOL bInitialState, LPCWSTR lpName)
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"CreateEventW");
    return CreateEventW(lpEventAttributes, bManualReset, bInitialState, lpName);
}

void WINAPI CustomGetSystemInfo(LPSYSTEM_INFO lpSystemInfo)
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetSystemInfo");
    return GetSystemInfo(lpSystemInfo);
}

LONG WINAPI CustomInterlockedCompareExchange(LONG volatile* Destination, LONG ExChange, LONG Comperand)
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"InterlockedCompareExchange");
    return _InterlockedCompareExchange(Destination, ExChange, Comperand);
}

void WINAPI CustomSleep(DWORD dwMilliseconds)
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"Sleep");
    return Sleep(dwMilliseconds);
}

void WINAPI CustomGetSystemTimeAsFileTime(LPFILETIME lpSystemTimeAsFileTime)
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetSystemTimeAsFileTime");
    return GetSystemTimeAsFileTime(lpSystemTimeAsFileTime);
}

DWORD WINAPI CustomGetCurrentProcessId()
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetCurrentProcessId");
    return GetCurrentProcessId();
}

LPSTR WINAPI CustomGetCommandLineA()
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetCommandLineA");
    return GetCommandLineA();
}

LPWSTR WINAPI CustomGetCommandLineW()
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetCommandLineW");
    return GetCommandLineW();
}

void WINAPI CustomAcquireSRWLockExclusive(PSRWLOCK SRWLock)
{
    LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"AcquireSRWLockExclusive");
    return AcquireSRWLockExclusive(SRWLock);
}

HANDLE WINAPI CustomCreateFileA(LPCSTR lpFileName, DWORD dwAccess, DWORD dwSharing, LPSECURITY_ATTRIBUTES saAttributes, DWORD dwCreation, DWORD dwAttributes, HANDLE hTemplate)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"CreateFileA");
        once = true;
    }
    return CreateFileA(lpFileName, dwAccess, dwSharing, saAttributes, dwCreation, dwAttributes, hTemplate);
}

HANDLE WINAPI CustomCreateFileW(LPCWSTR lpFileName, DWORD dwAccess, DWORD dwSharing, LPSECURITY_ATTRIBUTES saAttributes, DWORD dwCreation, DWORD dwAttributes, HANDLE hTemplate)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"CreateFileW");
        once = true;
    }
    return CreateFileW(lpFileName, dwAccess, dwSharing, saAttributes, dwCreation, dwAttributes, hTemplate);
}

DWORD WINAPI CustomGetFileAttributesA(LPCSTR lpFileName)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetFileAttributesA");
        once = true;
    }
    return GetFileAttributesA(lpFileName);
}

DWORD WINAPI CustomGetFileAttributesW(LPCWSTR lpFileName)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetFileAttributesW");
        once = true;
    }
    return GetFileAttributesW(lpFileName);
}

BOOL WINAPI CustomGetFileAttributesExA(LPCSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInformation)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetFileAttributesExA");
        once = true;
    }
    return GetFileAttributesExA(lpFileName, fInfoLevelId, lpFileInformation);
}

BOOL WINAPI CustomGetFileAttributesExW(LPCWSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInformation)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"GetFileAttributesExW");
        once = true;
    }
    return GetFileAttributesExW(lpFileName, fInfoLevelId, lpFileInformation);
}

HANDLE WINAPI CustomFindFirstFileA(LPCSTR lpFileName, LPWIN32_FIND_DATAA lpFindFileData)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"FindFirstFileA");
        once = true;
    }
    return FindFirstFileA(lpFileName, lpFindFileData);
}

BOOL WINAPI CustomFindNextFileA(HANDLE hFindFile, LPWIN32_FIND_DATAA lpFindFileData)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"FindNextFileA");
        once = true;
    }
    return FindNextFileA(hFindFile, lpFindFileData);
}

HANDLE WINAPI CustomFindFirstFileW(LPCWSTR lpFileName, LPWIN32_FIND_DATAW lpFindFileData)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"FindFirstFileW");
        once = true;
    }
    return FindFirstFileW(lpFileName, lpFindFileData);
}

BOOL WINAPI CustomFindNextFileW(HANDLE hFindFile, LPWIN32_FIND_DATAW lpFindFileData)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"FindNextFileW");
        once = true;
    }
    return FindNextFileW(hFindFile, lpFindFileData);
}

HANDLE WINAPI CustomFindFirstFileExA(LPCSTR lpFileName, FINDEX_INFO_LEVELS fInfoLevelId, WIN32_FIND_DATAA* lpFindFileData, FINDEX_SEARCH_OPS fSearchOp, LPVOID lpSearchFilter, DWORD dwAdditionalFlags)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"FindFirstFileExA");
        once = true;
    }
    return FindFirstFileExA(lpFileName, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
}

HANDLE WINAPI CustomFindFirstFileExW(LPCWSTR lpFileName, FINDEX_INFO_LEVELS fInfoLevelId, WIN32_FIND_DATAW* lpFindFileData, FINDEX_SEARCH_OPS fSearchOp, LPVOID lpSearchFilter, DWORD dwAdditionalFlags)
{
    static bool once = false;
    if (!once)
    {
        LoadPluginsAndRestoreIAT((uintptr_t)_ReturnAddress(), L"FindFirstFileExW");
        once = true;
    }
    return FindFirstFileExW(lpFileName, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
}



std::set<std::string> importedModulesList;


LONG WINAPI CustomUnhandledExceptionFilter(LPEXCEPTION_POINTERS ExceptionInfo)
{
    // step 1: prepare paths and timestamp (used only for log now)
    wchar_t     modulePath[MAX_PATH];     // full path to this DLL
    wchar_t     moduleDir[MAX_PATH];      // directory of this DLL
    wchar_t     moduleNameOnly[MAX_PATH]; // file name without extension
    wchar_t     filename[MAX_PATH];
    wchar_t     timestamp[128];
    __time64_t  time;
    struct tm   ltime;
    HANDLE      hFile;
    HWND        hWnd;

    // Get path to this loader DLL (script)
    if (GetModuleFileNameW(hm, modulePath, _countof(modulePath)) == 0)
    {
        // Fallback: use process EXE or current directory
        if (GetModuleFileNameW(GetModuleHandle(NULL), modulePath, _countof(modulePath)) == 0)
        {
            wcscpy_s(modulePath, L".\\unknown.dll");
        }
    }

    // Split into directory and file name
    wcscpy_s(moduleDir, modulePath);
    wchar_t* lastSlash = wcsrchr(moduleDir, L'\\');
    if (lastSlash)
    {
        // Copy file name (after '\')
        wcscpy_s(moduleNameOnly, lastSlash + 1);
        // Truncate to directory with trailing '\'
        *(lastSlash + 1) = L'\0';
    }
    else
    {
        // No slash? Assume current directory
        wcscpy_s(moduleDir, L".\\");
        wcscpy_s(moduleNameOnly, modulePath);
    }

    // Strip extension from moduleNameOnly
    wchar_t* dot = wcsrchr(moduleNameOnly, L'.');
    if (dot)
        *dot = L'\0';

    _time64(&time);
    _localtime64_s(&ltime, &time);
    wcsftime(timestamp, _countof(timestamp), L"%Y%m%d%H%M%S", &ltime);

    // step 2: write log in the same directory:
    // <dll_dir>\<dll_name>.<timestamp>.log
    swprintf_s(filename, L"%sCRASH.log", moduleDir);
    hFile = CreateFileW(filename, GENERIC_WRITE, FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    if (hFile != INVALID_HANDLE_VALUE)
    {
        auto Log = [ExceptionInfo, hFile](char* buffer, size_t size, bool reg, bool stack, bool trace)
            {
                if (LogException(buffer, size, (LPEXCEPTION_POINTERS)ExceptionInfo, reg, stack, trace))
                {
                    DWORD NumberOfBytesWritten = 0;
                    WriteFile(hFile, buffer, DWORD(strlen(buffer)), &NumberOfBytesWritten, NULL);
                }
            };

        // Try to make a very descriptive exception, for that we need to malloc a huge buffer.
        if (auto buffer = (char*)malloc(max_logsize_ever))
        {
            Log(buffer, max_logsize_ever, true, true, true);
            free(buffer);
        }
        else
        {
            // Use a static buffer, no need for any allocation
            static const auto size = max_logsize_basic + max_logsize_regs + max_logsize_stackdump;
            static char static_buf[size];
            static_assert(size <= max_static_buffer, "Static buffer is too big");

            Log(buffer = static_buf, sizeof(static_buf), true, true, false);
        }

        CloseHandle(hFile);
    }

    // step 3: exit the application (original behaviour)
    ShowCursor(TRUE);
    hWnd = FindWindowW(0, L"");
    SetForegroundWindow(hWnd);

    return EXCEPTION_CONTINUE_SEARCH;
}



void Init()
{


    std::wstring modulePath = GetModuleFileNameW(hm);
    std::wstring moduleName = modulePath.substr(modulePath.find_last_of(L"/\\") + 1);
    moduleName.resize(moduleName.find_last_of(L'.'));
    modulePath.resize(modulePath.find_last_of(L"/\\") + 1);

    iniPaths.emplace_back(modulePath + moduleName + L".ini");
    iniPaths.emplace_back(modulePath + L"COMP.ini");
    iniPaths.emplace_back(modulePath + L"scripts\\COMP.ini");


    // Read logging level BEFORE initializing logger
    auto loggingLevelString = TrimCopy(
        GetPrivateProfileStringW(TEXT("logging"), TEXT("level"), TEXT("info"), iniPaths));
    auto resolvedLogLevel = Logging::SetLevelFromString(loggingLevelString);

    // Now initialize logger – it will see Level::Off and skip file creation
    Logging::Initialize(std::filesystem::path(modulePath));




    // read full int value from all iniPaths
    g_HookMode = GetPrivateProfileIntW(L"globalsets", L"hookmode", 0, iniPaths);
    if (g_HookMode < 0 || g_HookMode > 3)
        g_HookMode = 0;

    LOG_INFO(L"hookmode=" << g_HookMode);

    LOG_INFO(L"Initializing Ultimate ASI Loader for module " << moduleName << L" (PID " << GetCurrentProcessId() << L")");
    LOG_INFO(L"Log file: " << Logging::GetLogFilePath().wstring() << L" | Level: " << Logging::ToString(resolvedLogLevel));
    for (const auto& path : iniPaths)
    {
        LOG_DEBUG(L"Configuration path: " << path);
    }

    // Removed nForceEPHook / nDontLoadFromDllMain - controlled by hookmode
    sLoadFromAPI = GetPrivateProfileStringW(TEXT("globalsets"), TEXT("loadfromapi"), L"", iniPaths);
    auto nFindModule = GetPrivateProfileIntW(TEXT("globalsets"), TEXT("findmodule"), FALSE, iniPaths);

    // New: crashdumps option controls crash dump behaviour
    // 0 or missing  -> disabled
    // 1             -> enabled
    int nCrashDumps = GetPrivateProfileIntW(TEXT("globalsets"), TEXT("crashdumps"), 0, iniPaths);

    LOG_INFO(L"findmodule=" << nFindModule
        << L", crashdumps=" << nCrashDumps);
    if (!sLoadFromAPI.empty())
    {
        LOG_INFO(L"loadfromapi=" << sLoadFromAPI);
    }

    const bool enableCrashDumps = (nCrashDumps != 0);

    if (enableCrashDumps)
    {
        LOG_DEBUG(L"Crash dumps enabled via INI, installing exception filter");
        SetUnhandledExceptionFilter(CustomUnhandledExceptionFilter);
        // Now stub out CustomUnhandledExceptionFilter so NO ONE ELSE can set it!
#if !X64
        uint32_t ret = 0x900004C2; // ret4
#else
        uint32_t ret = 0x909090C3; // ret
#endif
        DWORD protect[2];
        VirtualProtect(&SetUnhandledExceptionFilter, sizeof(ret), PAGE_EXECUTE_READWRITE, &protect[0]);
        memcpy(&SetUnhandledExceptionFilter, &ret, sizeof(ret));
        VirtualProtect(&SetUnhandledExceptionFilter, sizeof(ret), protect[0], &protect[1]);
    }
    else
    {
        LOG_INFO(L"Crash dump generation disabled by configuration (crashdumps = 0)");
    }




    LOG_INFO(L"Using Silent-style GetStartupInfo hook (default).");

}

void Main_DoInit()
{
    // This call implies that the Entry Point hook was triggered (HookMode 0 or 1)
    Init();


    LOG_INFO(L"[ENTRY POINT HOOK] Game Entry Point reached via Hook.");
    LOG_INFO(L"Deciding execution path based on HookMode = " << g_HookMode);


    if (g_HookMode == 0)
    {
        // Mode 0: Hybrid (EP+IAT)
        LOG_INFO(L"[HOOK MODE 0] Hybrid (Entry Point + IAT).");
        LOG_INFO(L"Action: Patching GetStartupInfo IAT. Plugins will NOT load yet.");
        LOG_INFO(L"Reason: Waiting for game to unpack/initialize via GetStartupInfo.");

        PatchGetStartupInfoIAT();

        LOG_INFO(L"Status: IAT Patched. Returning control to game code.");
    }
    else
    {
        // Mode 1: EP-only (HookMode 1)
        LOG_INFO(L"[HOOK MODE 1] Entry Point Only.");
        LOG_INFO(L"Action: Calling LoadEverything() immediately.");
        LOG_INFO(L"Reason: HookMode is not 0. Ignoring IAT delay.");

        LoadEverything();
    }

    // Restore original EP so the game can start normally.
    DWORD oldProtect;
    VirtualProtect(originalEP, 5, PAGE_EXECUTE_READWRITE, &oldProtect);
    *(DWORD*)originalEP = *(DWORD*)&originalCode;
    *(BYTE*)(originalEP + 4) = originalCode[4];
    VirtualProtect(originalEP, 5, oldProtect, &oldProtect);


    LOG_INFO(L"[ENTRY POINT HOOK] Original code restored. Resuming execution.");
}


// NEW FUNCTION - takes over Entry Point
void __declspec(naked) EntryPoint_Hook()
{
    __asm
    {
        call    Main_DoInit
        jmp     originalEP
    }
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID /*lpReserved*/)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        hm = hModule;

        // Fast read of HookMode from root COMP.ini
        wchar_t modulePath[MAX_PATH];
        GetModuleFileNameW(hm, modulePath, MAX_PATH);
        std::wstring moduleDir = modulePath;
        moduleDir = moduleDir.substr(0, moduleDir.find_last_of(L"/\\") + 1);
        std::wstring compIni = moduleDir + L"COMP.ini";

        // Read 'hookmode' from COMP.ini
        int hookModeDllMain = ::GetPrivateProfileIntW(
            L"globalsets",
            L"hookmode",
            0,
            compIni.c_str());

        if (hookModeDllMain < 0 || hookModeDllMain > 3)
            hookModeDllMain = 0;

        if (hookModeDllMain == 3)
        {
            // Mode 3: Direct Load (DllMain)
            Init();
            LOG_INFO(L"[HOOK MODE 3] Direct Load (DllMain).");
            LOG_INFO(L"Action: Loading everything NOW inside DllMain.");
            LOG_INFO(L"Warning: This ignores Entry Point and IAT logic (Risk of deadlock).");


            LoadEverything();
        }
        else if (hookModeDllMain == 2)
        {
            // Mode 2: IAT-only
            Init();
            LOG_INFO(L"[HOOK MODE 2] IAT-only (No Entry Point Hook).");
            LOG_INFO(L"Action: Patching GetStartupInfo IAT now.");
            LOG_INFO(L"Reason: Entry Point hooking skipped by config.");


            PatchGetStartupInfoIAT();
        }
        else
        {
            // Modes 0 (Hybrid) and 1 (Entry Point):
            // Setup EP hook. Logic continues in EntryPoint_Hook -> Main_DoInit

            hExecutableInstance_UASIL = GetModuleHandle(NULL);
            if (hExecutableInstance_UASIL)
            {
                IMAGE_NT_HEADERS* ntHeader = (IMAGE_NT_HEADERS*)((DWORD)hExecutableInstance_UASIL + ((IMAGE_DOS_HEADER*)hExecutableInstance_UASIL)->e_lfanew);
                BYTE* ep = (BYTE*)((DWORD)hExecutableInstance_UASIL + ntHeader->OptionalHeader.AddressOfEntryPoint);

                DWORD oldProtect;
                VirtualProtect(ep, 5, PAGE_EXECUTE_READWRITE, &oldProtect);

                *(DWORD*)&originalCode = *(DWORD*)ep;
                originalCode[4] = *(ep + 4);

                int newEP = (int)EntryPoint_Hook - ((int)ep + 5);
                ep[0] = 0xE9;
                *(int*)&ep[1] = newEP;
                VirtualProtect(ep, 5, oldProtect, &oldProtect);

                originalEP = ep;
            }
        }
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        // .
    }
    return TRUE;
}