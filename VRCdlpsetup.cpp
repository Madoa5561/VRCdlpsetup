#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "user32.lib")

namespace fs = std::filesystem;

namespace {

constexpr wchar_t kUserAgent[] = L"VRCdlpsetup/1.1";
constexpr wchar_t kUpdateMutexName[] = L"Local\\VRCdlpUpdateMutex";
constexpr wchar_t kBgUpdateFlag[] = L"--vrcdlp-bg-update";
constexpr ULONGLONG kOneHour100ns = 36000000000ULL;
constexpr ULONGLONG kOneDay100ns = 864000000000ULL;

struct WinHttpHandle {
    HINTERNET h = nullptr;
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET handle) : h(handle) {}
    ~WinHttpHandle() {
        if (h) WinHttpCloseHandle(h);
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    explicit operator bool() const { return h != nullptr; }
};

struct WinHandle {
    HANDLE h = nullptr;
    WinHandle() = default;
    explicit WinHandle(HANDLE handle) : h(handle) {}
    ~WinHandle() {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    WinHandle(const WinHandle&) = delete;
    WinHandle& operator=(const WinHandle&) = delete;
    explicit operator bool() const { return h != nullptr && h != INVALID_HANDLE_VALUE; }
};

bool ntOk(NTSTATUS status) {
    return status >= 0;
}

fs::path getExePath() {
    std::wstring buf(MAX_PATH, L'\0');
    while (true) {
        DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) return {};
        if (len < buf.size() - 1) {
            buf.resize(len);
            return fs::path(buf);
        }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2);
    }
}

bool fileExists(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

std::wstring quoteArg(const std::wstring& s) {
    if (s.find_first_of(L" \t\"") == std::wstring::npos) {
        return s;
    }
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t c : s) {
        if (c == L'\\') {
            backslashes++;
        } else if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            out.append(backslashes, L'\\');
            out.push_back(c);
            backslashes = 0;
        }
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    });
    return s;
}

bool httpGetToString(const std::wstring& host, const std::wstring& path, std::string& out) {
    out.clear();
    WinHttpHandle session(WinHttpOpen(
        kUserAgent,
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0));
    if (!session) return false;

    WinHttpSetTimeouts(session.h, 3000, 3000, 5000, 5000);

    WinHttpHandle connect(WinHttpConnect(session.h, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connect) return false;

    WinHttpHandle request(WinHttpOpenRequest(
        connect.h, L"GET", path.c_str(),
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request) return false;

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        return false;
    }
    if (!WinHttpReceiveResponse(request.h, nullptr)) {
        return false;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             nullptr, &statusCode, &statusSize, nullptr) ||
        statusCode != 200) {
        return false;
    }

    while (true) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request.h, &avail)) return false;
        if (avail == 0) break;

        std::vector<char> buf(avail);
        DWORD read = 0;
        if (!WinHttpReadData(request.h, buf.data(), avail, &read)) return false;
        if (read == 0) break;
        out.append(buf.data(), read);
    }
    return true;
}

bool downloadFile(const std::wstring& host, const std::wstring& path, const fs::path& dest) {
    WinHttpHandle session(WinHttpOpen(
        kUserAgent,
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0));
    if (!session) return false;

    WinHttpSetTimeouts(session.h, 5000, 5000, 10000, 30000);

    WinHttpHandle connect(WinHttpConnect(session.h, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connect) return false;

    WinHttpHandle request(WinHttpOpenRequest(
        connect.h, L"GET", path.c_str(),
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request) return false;

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        return false;
    }
    if (!WinHttpReceiveResponse(request.h, nullptr)) {
        return false;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             nullptr, &statusCode, &statusSize, nullptr) ||
        statusCode != 200) {
        return false;
    }

    std::ofstream file(dest, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) return false;

    while (true) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request.h, &avail)) return false;
        if (avail == 0) break;

        std::vector<char> buf(avail);
        DWORD read = 0;
        if (!WinHttpReadData(request.h, buf.data(), avail, &read)) return false;
        if (read == 0) break;

        file.write(buf.data(), static_cast<std::streamsize>(read));
        if (!file.good()) return false;
    }

    file.flush();
    return file.good();
}

std::string latestVersion() {
    std::string json;
    if (!httpGetToString(L"api.github.com", L"/repos/yt-dlp/yt-dlp/releases/latest", json)) {
        return {};
    }
    size_t keyPos = json.find("\"tag_name\"");
    if (keyPos == std::string::npos) return {};
    size_t colonPos = json.find(':', keyPos + 10);
    if (colonPos == std::string::npos) return {};
    size_t startQuote = json.find('"', colonPos + 1);
    if (startQuote == std::string::npos) return {};
    size_t endQuote = json.find('"', startQuote + 1);
    if (endQuote == std::string::npos || endQuote <= startQuote + 1) return {};

    std::string tag = json.substr(startQuote + 1, endQuote - startQuote - 1);
    for (char c : tag) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_')) {
            return {};
        }
    }
    return tag;
}

std::string fetchExpectedSha256(const std::wstring& tag) {
    std::wstring path = tag.empty()
        ? L"/yt-dlp/yt-dlp/releases/latest/download/SHA2-256SUMS"
        : (L"/yt-dlp/yt-dlp/releases/download/" + tag + L"/SHA2-256SUMS");

    std::string body;
    if (!httpGetToString(L"github.com", path, body)) {
        return {};
    }

    size_t pos = 0;
    while (pos < body.size()) {
        size_t eol = body.find('\n', pos);
        if (eol == std::string::npos) eol = body.size();
        std::string line = body.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        pos = eol + 1;

        size_t space = line.find(' ');
        if (space == 64) {
            std::string name = line.substr(space);
            size_t firstNonSpace = name.find_first_not_of(" *");
            if (firstNonSpace != std::string::npos && name.substr(firstNonSpace) == "yt-dlp.exe") {
                return toLowerAscii(line.substr(0, 64));
            }
        }
    }
    return {};
}

std::string computeFileSha256(const fs::path& path) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    std::string result;

    if (!ntOk(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        return {};
    }

    DWORD objLen = 0, hashLen = 0, cbData = 0;
    bool ok = ntOk(BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0)) &&
              ntOk(BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen), &cbData, 0));

    std::vector<BYTE> hashObj(objLen);
    std::vector<BYTE> hash(hashLen);

    if (ok && ntOk(BCryptCreateHash(hAlg, &hHash, hashObj.data(), objLen, nullptr, 0, 0))) {
        std::ifstream file(path, std::ios::binary);
        if (file.is_open()) {
            std::vector<char> buf(65536);
            while (file) {
                file.read(buf.data(), static_cast<std::streamsize>(buf.size()));
                std::streamsize n = file.gcount();
                if (n > 0) {
                    if (!ntOk(BCryptHashData(hHash, reinterpret_cast<PUCHAR>(buf.data()), static_cast<ULONG>(n), 0))) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok && file.eof() && ntOk(BCryptFinishHash(hHash, hash.data(), hashLen, 0))) {
                result.reserve(hashLen * 2);
                static constexpr char kHex[] = "0123456789abcdef";
                for (BYTE b : hash) {
                    result.push_back(kHex[(b >> 4) & 0xF]);
                    result.push_back(kHex[b & 0xF]);
                }
            }
        }
        BCryptDestroyHash(hHash);
    }

    BCryptCloseAlgorithmProvider(hAlg, 0);
    return result;
}

bool isValidPE(const fs::path& path) {
    WinHandle f(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!f) return false;
    BYTE header[2] = {};
    DWORD read = 0;
    return ReadFile(f.h, header, 2, &read, nullptr) && read == 2 && header[0] == 'M' && header[1] == 'Z';
}

bool replaceFileRetry(const fs::path& src, const fs::path& dst, int maxRetries = 10) {
    for (int i = 0; i < maxRetries; ++i) {
        if (MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return true;
        }
        DWORD err = GetLastError();
        if (err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION && err != ERROR_ACCESS_DENIED) {
            break;
        }
        Sleep(500);
    }
    return false;
}

std::string loadVersion(const fs::path& verPath) {
    std::ifstream f(verPath);
    std::string v;
    if (f >> v) return v;
    return {};
}

bool saveVersion(const fs::path& verPath, const std::string& v) {
    std::ofstream f(verPath, std::ios::trunc);
    if (!f.is_open()) return false;
    f << v;
    f.flush();
    return f.good();
}

void setVersionTimestampOffset(const fs::path& verPath, ULONGLONG subtract100ns) {
    WinHandle f(CreateFileW(verPath.c_str(), FILE_WRITE_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!f) return;
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER u{};
    u.LowPart = now.dwLowDateTime;
    u.HighPart = now.dwHighDateTime;
    if (u.QuadPart > subtract100ns) u.QuadPart -= subtract100ns;
    FILETIME target{};
    target.dwLowDateTime = u.LowPart;
    target.dwHighDateTime = u.HighPart;
    SetFileTime(f.h, nullptr, nullptr, &target);
}

bool shouldCheckUpdate(const fs::path& verPath) {
    WIN32_FILE_ATTRIBUTE_DATA verData{};
    if (!GetFileAttributesExW(verPath.c_str(), GetFileExInfoStandard, &verData)) {
        return true;
    }
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER uNow{}, uFile{};
    uNow.LowPart = now.dwLowDateTime;
    uNow.HighPart = now.dwHighDateTime;
    uFile.LowPart = verData.ftLastWriteTime.dwLowDateTime;
    uFile.HighPart = verData.ftLastWriteTime.dwHighDateTime;
    if (uNow.QuadPart <= uFile.QuadPart) {
        return false;
    }
    return (uNow.QuadPart - uFile.QuadPart) > kOneDay100ns;
}

bool updateYtdlp(const fs::path& dir, const fs::path& real, const std::string& tag = {}) {
    std::wstring wTag = utf8ToWide(tag);
    std::wstring dlPath = wTag.empty()
        ? L"/yt-dlp/yt-dlp/releases/latest/download/yt-dlp.exe"
        : (L"/yt-dlp/yt-dlp/releases/download/" + wTag + L"/yt-dlp.exe");

    fs::path tmp = dir / (L"yt-dlp_real_" + std::to_wstring(GetCurrentProcessId()) + L".tmp");
    std::error_code ec;

    if (!downloadFile(L"github.com", dlPath, tmp)) {
        fs::remove(tmp, ec);
        return false;
    }
    if (!fileExists(tmp) || !isValidPE(tmp)) {
        fs::remove(tmp, ec);
        return false;
    }

    std::string expectedHash = fetchExpectedSha256(wTag);
    if (!expectedHash.empty()) {
        std::string actualHash = computeFileSha256(tmp);
        if (actualHash.empty() || actualHash != expectedHash) {
            fs::remove(tmp, ec);
            return false;
        }
    }

    if (!replaceFileRetry(tmp, real)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

void cleanupOldTempDirs(const fs::path& tempDir) {
    std::error_code ec;
    if (!fs::is_directory(tempDir, ec)) return;
    auto now = fs::file_time_type::clock::now();
    for (const auto& entry : fs::directory_iterator(tempDir, ec)) {
        if (ec) break;
        std::wstring fname = entry.path().filename().wstring();
        if (entry.is_directory(ec) && fname.rfind(L"_MEI", 0) == 0) {
            auto mtime = entry.last_write_time(ec);
            if (!ec && (now - mtime) > std::chrono::hours(6)) {
                fs::remove_all(entry.path(), ec);
                ec.clear();
            }
        }
    }
}

void performBackgroundUpdate(const fs::path& dir, const fs::path& real, const fs::path& verPath, const fs::path& tempDir) {
    WinHandle mutex(CreateMutexW(nullptr, FALSE, kUpdateMutexName));
    if (!mutex) return;
    if (WaitForSingleObject(mutex.h, 0) != WAIT_OBJECT_0) {
        return;
    }

    cleanupOldTempDirs(tempDir);

    if (shouldCheckUpdate(verPath)) {
        std::string latest = latestVersion();
        if (latest.empty()) {
            // Back off for 1 hour on API/network failure instead of retrying every playback
            if (fileExists(verPath)) {
                setVersionTimestampOffset(verPath, kOneDay100ns - kOneHour100ns);
            }
        } else {
            std::string local = loadVersion(verPath);
            if (latest == local) {
                setVersionTimestampOffset(verPath, 0);
            } else if (updateYtdlp(dir, real, latest)) {
                saveVersion(verPath, latest);
            }
        }
    }

    ReleaseMutex(mutex.h);
}

void spawnBackgroundUpdate(const fs::path& self) {
    std::wstring cmd = quoteArg(self.wstring()) + L" " + kBgUpdateFlag;
    STARTUPINFOW si{};
    PROCESS_INFORMATION pi{};
    si.cb = sizeof(si);
    if (CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
}

std::wstring extractForwardedArgs() {
    const wchar_t* p = GetCommandLineW();
    if (!p) return {};
    while (*p == L' ' || *p == L'\t') ++p;

    // Skip argv[0] (quoted or unquoted)
    if (*p == L'"') {
        ++p;
        while (*p && *p != L'"') ++p;
        if (*p == L'"') ++p;
    } else {
        while (*p && *p != L' ' && *p != L'\t') ++p;
    }

    while (*p == L' ' || *p == L'\t') ++p;
    return std::wstring(p);
}

int runReal(const fs::path& exe, const fs::path& cookiesPath) {
    std::wstring args = extractForwardedArgs();
    std::wstring cmd = quoteArg(exe.wstring());

    if (fileExists(cookiesPath) && args.find(L"--cookies") == std::wstring::npos) {
        cmd += L" --cookies ";
        cmd += quoteArg(cookiesPath.wstring());
    }
    if (!args.empty()) {
        cmd += L" ";
        cmd += args;
    }

    HANDLE hStdIn = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hStdOut = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE hStdErr = GetStdHandle(STD_ERROR_HANDLE);
    if (hStdIn && hStdIn != INVALID_HANDLE_VALUE)
        SetHandleInformation(hStdIn, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    if (hStdOut && hStdOut != INVALID_HANDLE_VALUE)
        SetHandleInformation(hStdOut, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    if (hStdErr && hStdErr != INVALID_HANDLE_VALUE)
        SetHandleInformation(hStdErr, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

    WinHandle job(CreateJobObjectW(nullptr, nullptr));
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }

    STARTUPINFOW si{};
    PROCESS_INFORMATION pi{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hStdIn;
    si.hStdOutput = hStdOut;
    si.hStdError = hStdErr;

    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                        CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
        return 1;
    }

    WinHandle hProc(pi.hProcess);
    WinHandle hThread(pi.hThread);

    if (job) {
        AssignProcessToJobObject(job.h, hProc.h);
    }
    ResumeThread(hThread.h);

    WaitForSingleObject(hProc.h, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(hProc.h, &code);
    return static_cast<int>(code);
}

void runSetup(const fs::path& self, const fs::path& dir) {
    fs::path ytdlp = dir / L"yt-dlp.exe";
    fs::path real = dir / L"yt-dlp_real.exe";
    fs::path verPath = dir / L"yt-dlp_version.txt";

    if (fileExists(ytdlp)) {
        SetFileAttributesW(ytdlp.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!DeleteFileW(ytdlp.c_str())) {
            MessageBoxW(nullptr,
                        L"Failed to replace yt-dlp.exe.\nPlease close VRChat and try again.",
                        L"VRCdlp", MB_ICONERROR);
            return;
        }
    }

    std::string latest = latestVersion();
    if (!updateYtdlp(dir, real, latest)) {
        MessageBoxW(nullptr, L"Download or verification of yt-dlp.exe failed.", L"VRCdlp", MB_ICONERROR);
        return;
    }

    if (!CopyFileW(self.c_str(), ytdlp.c_str(), FALSE)) {
        MessageBoxW(nullptr, L"Failed to copy wrapper to yt-dlp.exe.", L"VRCdlp", MB_ICONERROR);
        return;
    }
    SetFileAttributesW(ytdlp.c_str(), FILE_ATTRIBUTE_READONLY);

    if (!latest.empty()) {
        saveVersion(verPath, latest);
    }

    MessageBoxW(nullptr, L"Setup complete!", L"VRCdlp", MB_ICONINFORMATION);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    fs::path self = getExePath();
    if (self.empty()) return 1;

    fs::path dir = self.parent_path();
    std::wstring name = self.filename().wstring();
    fs::path real = dir / L"yt-dlp_real.exe";
    fs::path verPath = dir / L"yt-dlp_version.txt";
    fs::path cookiesPath = dir / L"cookies.txt";
    fs::path tempDir = dir / L"tmp";

    std::error_code ec;
    fs::create_directories(tempDir, ec);
    SetEnvironmentVariableW(L"TEMP", tempDir.c_str());
    SetEnvironmentVariableW(L"TMP", tempDir.c_str());

    if (_wcsicmp(name.c_str(), L"VRCdlpsetup.exe") == 0) {
        runSetup(self, dir);
        return 0;
    }

    if (argc == 2 && wcscmp(argv[1], kBgUpdateFlag) == 0) {
        performBackgroundUpdate(dir, real, verPath, tempDir);
        return 0;
    }

    if (!fileExists(real)) {
        WinHandle mutex(CreateMutexW(nullptr, FALSE, kUpdateMutexName));
        if (mutex) WaitForSingleObject(mutex.h, 30000);
        if (!fileExists(real)) {
            std::string latest = latestVersion();
            if (updateYtdlp(dir, real, latest) && !latest.empty()) {
                saveVersion(verPath, latest);
            }
        }
        if (mutex) ReleaseMutex(mutex.h);
        if (!fileExists(real)) return 1;
    } else if (shouldCheckUpdate(verPath)) {
        spawnBackgroundUpdate(self);
    }

    return runReal(real, cookiesPath);
}