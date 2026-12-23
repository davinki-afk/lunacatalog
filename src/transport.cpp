#include "transport.h"
#include "localization.h"
#include "../res/version.h"

#include <objbase.h>
#include <curl/curl.h>
#include <future>
#include <algorithm>
#include <cwctype>
#include <cstring>
#include <limits>
#include <memory>
#include <sstream>
#include <vector>

namespace luna {
namespace {

std::wstring Join(const std::wstring& folder, const std::wstring& name) {
    return folder + (folder.back() == L'\\' ? L"" : L"\\") + name;
}

std::wstring TempDirectory() {
    wchar_t buffer[MAX_PATH + 1];
    const DWORD length = GetTempPathW(ARRAYSIZE(buffer), buffer);
    if (!length || length >= ARRAYSIZE(buffer)) throw std::wstring(Tr(L"Не удалось найти папку временных файлов.", L"Could not find the temporary folder."));
    return buffer;
}

class TempFile {
public:
    explicit TempFile(const std::wstring& folder) {
        GUID id;
        if (FAILED(CoCreateGuid(&id))) throw std::wstring(Tr(L"Не удалось создать временный файл.", L"Could not create a temporary file."));
        wchar_t name[40];
        StringFromGUID2(id, name, ARRAYSIZE(name));
        const auto candidate = Join(folder, std::wstring(L"~luna-") + name + L".tmp");
        file.reset(CreateFileW(candidate.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                               nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr));
        if (!file) throw std::wstring(Tr(L"Не удалось создать временный файл в выбранной папке.", L"Could not create a temporary file in the selected folder."));
        path = candidate;
    }

    ~TempFile() {
        file.reset();
        if (!path.empty()) DeleteFileW(path.c_str());
    }

    Handle file;
    std::wstring path;
};

std::string ReadFileContents(HANDLE file, DWORD limit) {
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size) || size.QuadPart > limit)
        throw std::wstring(Tr(L"Размер ответа превышает допустимый предел.", L"The response exceeds the size limit."));
    if (size.QuadPart == 0) return {};
    std::string result(static_cast<size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    if (SetFilePointer(file, 0, nullptr, FILE_BEGIN) != 0 ||
        !ReadFile(file, &result[0], static_cast<DWORD>(result.size()), &read, nullptr) ||
        read != result.size())
        throw std::wstring(Tr(L"Не удалось прочитать ответ.", L"Could not read the response."));
    return result;
}

std::string Trim(std::string value) {
    const auto start = value.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    return value.substr(start, value.find_last_not_of(" \t\r\n") - start + 1);
}

struct DownloadHeaders {
    int status = 0;
    LONGLONG length = 0;
    LONGLONG rangeStart = -1;
    std::string etag, disposition;
    bool complete = false;
};

DownloadHeaders ParseDownloadHeaders(const std::string& contents) {
    DownloadHeaders headers;
    std::istringstream lines(contents);
    std::string line;
    bool encoded = false;
    while (std::getline(lines, line)) {
        if (line.compare(0, 5, "HTTP/") == 0) {
            headers = {};
            encoded = false;
            std::istringstream status(line);
            std::string protocol;
            status >> protocol >> headers.status;
        } else if (line == "\r" || line.empty()) {
            headers.complete = true;
        } else if (!headers.complete) {
            if (_strnicmp(line.c_str(), "Content-Length:", 15) == 0 && headers.status == 200) {
                std::istringstream value(Trim(line.substr(15)));
                LONGLONG length = 0;
                if ((value >> length) && value.eof() && length > 0) headers.length = length;
            } else if (_strnicmp(line.c_str(), "Content-Range:", 14) == 0 && headers.status == 206) {
                std::istringstream value(Trim(line.substr(14)));
                std::string unit;
                LONGLONG first = 0, last = 0, total = 0;
                char dash = 0, slash = 0;
                if ((value >> unit >> first >> dash >> last >> slash >> total) && value.eof() &&
                    unit == "bytes" && dash == '-' && slash == '/' && first >= 0 && first <= last &&
                    total > 0 && last == total - 1) {
                    headers.rangeStart = first;
                    headers.length = total;
                }
            } else if (_strnicmp(line.c_str(), "ETag:", 5) == 0) {
                const auto tag = Trim(line.substr(5));
                if (tag.size() >= 2 && tag.front() == '"' && tag.back() == '"' &&
                    std::all_of(tag.begin(), tag.end(), [](unsigned char ch) { return ch >= 32 && ch < 127; }))
                    headers.etag = tag;
            } else if (_strnicmp(line.c_str(), "Content-Disposition:", 20) == 0) {
                headers.disposition = Trim(line.substr(20));
            } else if (_strnicmp(line.c_str(), "Transfer-Encoding:", 18) == 0) {
                encoded = true;
            }
        }
    }
    if (encoded && headers.status == 200) headers.length = 0;
    return headers;
}

void WaitForDownload(const Transfer& transfer) {
    if (!transfer.downloadRunning) return;
    const HANDLE handles[] = {transfer.stop, transfer.downloadRunning};
    if (WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, INFINITE) != WAIT_OBJECT_0 + 1)
        throw std::wstring(Tr(L"Запрос отменён.", L"Request cancelled."));
}

void ResizeDownload(HANDLE file, LONGLONG size) {
    LARGE_INTEGER offset = {};
    offset.QuadPart = size;
    if (!SetFilePointerEx(file, offset, nullptr, FILE_BEGIN) || !SetEndOfFile(file))
        throw std::wstring(Tr(L"Не удалось сохранить частично скачанный файл.", L"Could not save the partial download."));
}

int Hex(char value) {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

std::string UnescapeUrl(const std::string& value) {
    std::string decoded;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%' && i + 2 < value.size()) {
            const int high = Hex(value[i + 1]);
            const int low = Hex(value[i + 2]);
            if (high >= 0 && low >= 0) {
                decoded += static_cast<char>(high * 16 + low);
                i += 2;
                continue;
            }
        }
        decoded += value[i];
    }
    return decoded;
}

std::wstring AttachmentName(const std::string& disposition) {
    std::string plain;
    auto start = disposition.find(';');
    while (start != std::string::npos) {
        const auto equals = disposition.find('=', start + 1);
        if (equals == std::string::npos) break;
        auto key = Trim(disposition.substr(start + 1, equals - start - 1));
        std::transform(key.begin(), key.end(), key.begin(), [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : c;
        });
        auto valueStart = disposition.find_first_not_of(" \t", equals + 1);
        if (valueStart == std::string::npos) break;
        std::string value;
        if (disposition[valueStart] == '"') {
            ++valueStart;
            for (; valueStart < disposition.size() && disposition[valueStart] != '"'; ++valueStart) {
                if (disposition[valueStart] == '\\' && valueStart + 1 < disposition.size()) ++valueStart;
                value += disposition[valueStart];
            }
            start = disposition.find(';', valueStart);
        } else {
            start = disposition.find(';', valueStart);
            value = Trim(disposition.substr(valueStart, start - valueStart));
        }
        if (key == "filename") plain = value;
        if (key == "filename*" && _strnicmp(value.c_str(), "utf-8'", 6) == 0) {
            const auto apostrophe = value.find('\'', 6);
            if (apostrophe != std::string::npos) {
                const auto decoded = FromUtf8(UnescapeUrl(value.substr(apostrophe + 1)));
                if (!decoded.empty()) return decoded;
            }
        }
    }
    const auto utf8 = FromUtf8(plain);
    if (!utf8.empty() || plain.empty()) return utf8;
    std::wstring latin1;
    for (unsigned char byte : plain) latin1 += static_cast<wchar_t>(byte);
    return latin1;
}

std::wstring NameFromUrl(std::string url) {
    url = url.substr(0, url.find_first_of("?#"));
    const auto path = url.find('/', url.find("://") == std::string::npos ? 0 : url.find("://") + 3);
    if (path == std::string::npos) return {};
    const auto name = url.substr(url.find_last_of('/') + 1);
    // Signed CDN URLs may end in an endpoint name such as /cdn/download.
    if (name.find('.') == std::string::npos) return {};
    return FromUtf8(UnescapeUrl(name));
}

std::wstring SafeFilename(std::wstring name) {
    const auto slash = name.find_last_of(L"/\\");
    if (slash != std::wstring::npos) name.erase(0, slash + 1);
    for (wchar_t& character : name) {
        if (character < 32 || wcschr(L"<>:\"/\\|?*", character) ||
            (character >= 0x202A && character <= 0x202E) ||
            (character >= 0x2066 && character <= 0x2069)) character = L'_';
    }
    while (!name.empty() && (name.back() == L'.' || name.back() == L' ')) name.pop_back();
    auto stem = name.substr(0, name.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back();
    std::transform(stem.begin(), stem.end(), stem.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(towupper(c));
    });
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
        (stem.size() == 4 && (stem.compare(0, 3, L"COM") == 0 || stem.compare(0, 3, L"LPT") == 0) &&
         ((stem[3] >= L'0' && stem[3] <= L'9') || wcschr(L"¹²³", stem[3]))))
        name.insert(name.begin(), L'_');
    return name;
}

std::wstring SaveFile(TempFile& output, const std::wstring& folder, const std::wstring& name,
                      HANDLE stop) {
    const auto dot = name.find_last_of(L'.');
    auto stem = dot != 0 ? name.substr(0, dot) : name;
    auto extension = dot != std::wstring::npos && dot != 0 ? name.substr(dot) : L"";
    if (extension.size() > 20) extension.clear();
    const int room = MAX_PATH - 12 - static_cast<int>(folder.size() + extension.size());
    if (room < 1) throw std::wstring(Tr(L"Путь к папке слишком длинный.", L"The folder path is too long."));
    if (stem.size() > static_cast<size_t>(room)) {
        stem.resize(room);
        if (stem.back() >= 0xD800 && stem.back() <= 0xDBFF) stem.pop_back();
    }
    if (!FlushFileBuffers(output.file.get())) throw std::wstring(Tr(L"Не удалось записать файл.", L"Could not write the file."));
    output.file.reset();
    if (!SetFileAttributesW(output.path.c_str(), FILE_ATTRIBUTE_NORMAL))
        throw std::wstring(Tr(L"Не удалось подготовить файл к сохранению.", L"Could not prepare the file for saving."));
    for (int attempt = 1; attempt <= 999; ++attempt) {
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) throw std::wstring(Tr(L"Загрузка отменена.", L"Download cancelled."));
        const auto suffix = attempt == 1 ? L"" : L" (" + std::to_wstring(attempt) + L")";
        const auto target = Join(folder, stem + suffix + extension);
        if (MoveFileW(output.path.c_str(), target.c_str())) {
            output.path.clear();
            return target;
        }
        const auto error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS)
            throw std::wstring(Tr(L"Не удалось сохранить файл. Код Windows ", L"Could not save the file. Windows error ")) + std::to_wstring(error) + L".";
    }
    throw std::wstring(Tr(L"Не удалось подобрать свободное имя файла.", L"Could not find an available file name."));
}

class CurlApi {
    HMODULE module_ = nullptr;

    template<class T>
    T Symbol(const char* name) {
        const auto address = GetProcAddress(module_, name);
        if (!address)
            throw std::wstring(Tr(L"Несовместимая версия libcurl.dll.", L"Incompatible libcurl.dll."));
        T function;
        static_assert(sizeof(function) == sizeof(address), "Unexpected function pointer size");
        memcpy(&function, &address, sizeof(function));
        return function;
    }

public:
    decltype(&curl_easy_init) easyInit;
    decltype(&curl_easy_cleanup) easyCleanup;
    decltype(&curl_easy_setopt) set;
    decltype(&curl_easy_getinfo) info;
    decltype(&curl_easy_perform) perform;
    decltype(&curl_slist_append) append;
    decltype(&curl_slist_free_all) freeList;
    decltype(&curl_global_cleanup) cleanup;

    explicit CurlApi(const std::wstring& directory) {
        module_ = LoadLibraryW(Join(directory, L"libcurl.dll").c_str());
        if (!module_)
            throw std::wstring(Tr(L"Не удалось загрузить libcurl.dll из папки LunaCatalog.",
                                  L"Could not load libcurl.dll from the LunaCatalog folder."));
        try {
            easyInit = Symbol<decltype(easyInit)>("curl_easy_init");
            easyCleanup = Symbol<decltype(easyCleanup)>("curl_easy_cleanup");
            set = Symbol<decltype(set)>("curl_easy_setopt");
            info = Symbol<decltype(info)>("curl_easy_getinfo");
            perform = Symbol<decltype(perform)>("curl_easy_perform");
            append = Symbol<decltype(append)>("curl_slist_append");
            freeList = Symbol<decltype(freeList)>("curl_slist_free_all");
            cleanup = Symbol<decltype(cleanup)>("curl_global_cleanup");
            const auto version = Symbol<decltype(&curl_version_info)>("curl_version_info");
            const auto init = Symbol<decltype(&curl_global_init)>("curl_global_init");
            const auto* details = version(CURLVERSION_FIRST);
            if (!details || details->version_num < 0x080600 || !details->ssl_version ||
                strncmp(details->ssl_version, "OpenSSL/", 8) != 0 || init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
                throw std::wstring(Tr(L"Требуется libcurl 8.6 или новее с OpenSSL.",
                                      L"libcurl 8.6 or newer with OpenSSL is required."));
        } catch (...) {
            FreeLibrary(module_);
            throw;
        }
    }

    ~CurlApi() {
        cleanup();
        FreeLibrary(module_);
    }
};

struct CurlTransfer {
    HANDLE output;
    const Transfer& transfer;
    DWORD limit;
    LONGLONG offset;
    const std::string& validator;
    JsonReply* accountReply;
    LONGLONG written = 0;
    bool paused = false;
    bool badRange = false;
    std::string rawHeaders, language;
    DownloadHeaders headers;

    static int Progress(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        auto& self = *static_cast<CurlTransfer*>(context);
        if (WaitForSingleObject(self.transfer.stop, 0) == WAIT_OBJECT_0) return 1;
        self.paused = self.transfer.downloadRunning &&
            WaitForSingleObject(self.transfer.downloadRunning, 0) == WAIT_TIMEOUT;
        return self.paused ? 1 : 0;
    }

    static size_t Header(char* data, size_t size, size_t count, void* context) {
        auto& self = *static_cast<CurlTransfer*>(context);
        const size_t bytes = size * count;
        try {
            if (bytes >= 5 && memcmp(data, "HTTP/", 5) == 0) {
                self.rawHeaders.clear();
                self.language.clear();
                self.headers = {};
            }
            if (self.headers.complete) return bytes;
            if (self.rawHeaders.size() + bytes > 64 * 1024) return 0;
            self.rawHeaders.append(data, bytes);
            if (bytes >= 17 && _strnicmp(data, "Content-Language:", 17) == 0)
                self.language = Trim(std::string(data + 17, bytes - 17));
            if ((bytes == 2 && memcmp(data, "\r\n", 2) == 0) ||
                (bytes == 1 && data[0] == '\n'))
                self.headers = ParseDownloadHeaders(self.rawHeaders);
            return bytes;
        } catch (...) {
            return 0;
        }
    }

    static size_t Write(char* data, size_t size, size_t count, void* context) {
        auto& self = *static_cast<CurlTransfer*>(context);
        const size_t bytes = size * count;
        if (Progress(context, 0, 0, 0, 0)) return 0;
        if (self.accountReply) {
            auto& body = self.accountReply->body;
            if (bytes > self.limit - body.size()) return 0;
            try {
                body.append(data, bytes);
                return bytes;
            } catch (...) {
                return 0;
            }
        }
        if (self.headers.status < 200 || self.headers.status >= 300) return bytes;
        if (self.offset && (self.headers.status != 206 || self.headers.rangeStart != self.offset ||
                            self.headers.etag != self.validator)) {
            self.badRange = true;
            return 0;
        }
        if (self.limit && self.written + bytes > self.limit) return 0;
        DWORD written = 0;
        if (!WriteFile(self.output, data, static_cast<DWORD>(bytes), &written, nullptr) || written != bytes)
            return 0;
        self.written += written;
        const auto total = self.offset + self.written;
        if (self.transfer.downloadedKiB)
            InterlockedExchange(self.transfer.downloadedKiB, static_cast<LONG>((std::min)(
                total / 1024, static_cast<LONGLONG>((std::numeric_limits<LONG>::max)()))));
        if (self.transfer.downloadPercent && self.headers.length)
            InterlockedExchange(self.transfer.downloadPercent, static_cast<LONG>((std::min)(
                99.0, 100.0 * total / self.headers.length)));
        return bytes;
    }
};

}

struct Http::Response {
    std::string disposition;
    std::string finalUrl;
    std::string validator;
    LONGLONG resumeAt = 0;
    bool paused = false;
    bool restart = false;
    std::string language;
};

std::string ToUtf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), value.size(), nullptr, 0, nullptr, nullptr);
    if (!size) throw std::wstring(Tr(L"Ошибка преобразования в UTF-8.", L"Could not encode UTF-8."));
    std::string result(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), value.size(), &result[0], size, nullptr, nullptr);
    return result;
}

std::wstring FromUtf8(const std::string& value) {
    if (value.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                           static_cast<int>(value.size()), nullptr, 0);
    if (!length) return {};
    std::wstring result(length, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                        static_cast<int>(value.size()), &result[0], length);
    return result;
}

Http::Http(const std::wstring& language, const ServerConfig& server) : language_(language), server_(server) {
    wchar_t path[MAX_PATH + 1];
    const DWORD length = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (!length || length >= ARRAYSIZE(path)) throw std::wstring(Tr(L"Не удалось найти папку LunaCatalog.", L"Could not find the LunaCatalog folder."));
    directory_.assign(path, length);
    directory_.resize(directory_.find_last_of(L'\\') + 1);
}

Http::Response Http::Fetch(const std::wstring& url, DWORD limit, HANDLE output,
                           const Transfer& transfer, const std::string& json, LONGLONG offset,
                           const std::string& validator, bool acceptAnySuccess,
                           JsonReply* accountReply, AccountMethod method, const std::string& access) const {
    if (!IsServerHttpUrl(url, server_) || url.find(L'\0') != std::wstring::npos)
        throw std::wstring(Tr(L"Сервер вернул недопустимый HTTP(S)-адрес.", L"The server returned an invalid HTTP(S) URL."));
    if (WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) throw std::wstring(Tr(L"Запрос отменён.", L"Request cancelled."));

    static const CurlApi curl(directory_);
    CurlTransfer state{output, transfer, limit, offset, validator, accountReply, 0, false, false, {}, {}, {}};
    std::unique_ptr<curl_slist, decltype(curl.freeList)> headers(nullptr, curl.freeList);
    const auto addHeader = [&](const std::string& value) {
        auto* updated = curl.append(headers.get(), value.c_str());
        if (!updated) throw std::bad_alloc();
        headers.release();
        headers.reset(updated);
    };
    if (!language_.empty()) addHeader("Accept-Language: " + ToUtf8(language_));
    if (!json.empty()) addHeader("Content-Type: application/json");
    if (offset) addHeader("If-Range: " + validator);
    if (!access.empty()) {
        if (access.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.") != std::string::npos)
            throw std::wstring(Tr(L"Недействительная сессия LunaStore.", L"Invalid LunaStore session."));
        addHeader("Authorization: Bearer " + access);
    }

    std::unique_ptr<CURL, decltype(curl.easyCleanup)> easy(curl.easyInit(), curl.easyCleanup);
    if (!easy) throw std::wstring(Tr(L"Не удалось создать запрос libcurl.", L"Could not create a libcurl request."));
    const auto set = [&](CURLoption option, auto value) {
        if (curl.set(easy.get(), option, value) != CURLE_OK)
            throw std::wstring(Tr(L"Не удалось настроить запрос libcurl.", L"Could not configure the libcurl request."));
    };
    set(CURLOPT_URL, ToUtf8(url).c_str());
    if (server_.proxyType == ProxyType::Direct) {
        set(CURLOPT_PROXY, "");
    } else if (server_.proxyType == ProxyType::Http || server_.proxyType == ProxyType::Socks5) {
        set(CURLOPT_PROXY, ToUtf8(server_.proxyAddress).c_str());
        set(CURLOPT_PROXYTYPE, static_cast<long>(server_.proxyType == ProxyType::Http ?
            CURLPROXY_HTTP : CURLPROXY_SOCKS5_HOSTNAME));
        set(CURLOPT_NOPROXY, "");
    }
    const bool plainHttp = _wcsnicmp(url.c_str(), L"http://", 7) == 0;
    const char* protocols = plainHttp ? "http,https" : "https";
    set(CURLOPT_PROTOCOLS_STR, protocols);
    set(CURLOPT_REDIR_PROTOCOLS_STR, protocols);
    set(CURLOPT_FOLLOWLOCATION, accountReply ? 0L : 1L);
    set(CURLOPT_MAXREDIRS, 8L);
    set(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
    set(CURLOPT_FAILONERROR, accountReply ? 0L : 1L);
    set(CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
    set(CURLOPT_SSL_VERIFYPEER, 1L);
    set(CURLOPT_SSL_VERIFYHOST, 2L);
    set(CURLOPT_SSL_OPTIONS, static_cast<long>((server_.nativeCa ? CURLSSLOPT_NATIVE_CA : 0) | CURLSSLOPT_NO_PARTIALCHAIN));
    set(CURLOPT_CAINFO, static_cast<const char*>(nullptr));
    set(CURLOPT_CAPATH, static_cast<const char*>(nullptr));
    const bool customCa = !server_.nativeCa && !server_.caFile.empty();
    const auto caFile = customCa ? server_.caFile : Join(directory_, L"cacert.pem");
    Handle certificate(CreateFileW(caFile.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!certificate && customCa)
        throw std::wstring(Tr(L"Не удалось открыть файл сертификатов.", L"Could not open the certificate file."));
    if (certificate) {
        auto pem = ReadFileContents(certificate.get(), 16 * 1024 * 1024);
        if (pem.empty())
            throw std::wstring(Tr(L"Файл сертификатов пуст.", L"The certificate file is empty."));
        curl_blob blob{&pem[0], pem.size(), CURL_BLOB_COPY};
        set(CURLOPT_CAINFO_BLOB, &blob);
        certificate.reset();
    }
    set(CURLOPT_NOSIGNAL, 1L);
    set(CURLOPT_CONNECTTIMEOUT, 12L);
    set(CURLOPT_LOW_SPEED_LIMIT, 1L);
    set(CURLOPT_LOW_SPEED_TIME, 30L);
    set(CURLOPT_USERAGENT, "LunaCatalog/" LUNACATALOG_VERSION_ASCII);
    set(CURLOPT_HTTPHEADER, headers.get());
    set(CURLOPT_HEADERFUNCTION, &CurlTransfer::Header);
    set(CURLOPT_HEADERDATA, &state);
    set(CURLOPT_WRITEFUNCTION, &CurlTransfer::Write);
    set(CURLOPT_WRITEDATA, &state);
    set(CURLOPT_XFERINFOFUNCTION, &CurlTransfer::Progress);
    set(CURLOPT_XFERINFODATA, &state);
    set(CURLOPT_NOPROGRESS, 0L);
    if (limit) {
        set(CURLOPT_TIMEOUT, 25L);
        set(CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(limit));
        set(CURLOPT_ACCEPT_ENCODING, "");
    }
    const auto range = std::to_string(offset) + "-";
    if (offset) set(CURLOPT_RANGE, range.c_str());
    if (!json.empty() || method == AccountMethod::Post) {
        set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(json.size()));
        set(CURLOPT_COPYPOSTFIELDS, json.c_str());
    }

    if (method == AccountMethod::Put) set(CURLOPT_CUSTOMREQUEST, "PUT");
    if (method == AccountMethod::Delete) set(CURLOPT_CUSTOMREQUEST, "DELETE");
    const auto code = curl.perform(easy.get());
    if (WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0)
        throw std::wstring(Tr(L"Запрос отменён.", L"Request cancelled."));

    long status = 0;
    char* effectiveUrl = nullptr;
    curl.info(easy.get(), CURLINFO_RESPONSE_CODE, &status);
    curl.info(easy.get(), CURLINFO_EFFECTIVE_URL, &effectiveUrl);
    const auto& received = state.headers;
    const auto total = offset + state.written;
    Response response;
    response.disposition = received.disposition;
    response.finalUrl = effectiveUrl ? effectiveUrl : "";
    response.language = state.language;
    if (state.paused) {
        response.paused = true;
        response.resumeAt = offset;
        response.validator = validator;
        if (received.complete && !received.etag.empty() &&
            (offset ? received.status == 206 && received.rangeStart == offset && received.etag == validator
                    : received.status == 200) &&
            state.written > 0 && (!received.length || total < received.length)) {
            response.resumeAt = total;
            response.validator = received.etag;
        }
        return response;
    }
    if (code == CURLE_PEER_FAILED_VERIFICATION || code == CURLE_SSL_CACERT_BADFILE)
        throw std::wstring(Tr(L"Ошибка проверки сертификата. Проверьте дату Windows и настройки сертификатов на вкладке «Сервер».",
                              L"Certificate verification failed. Check the Windows clock and certificate settings on the Server tab."));
    if (accountReply && code == CURLE_OK && status) {
        accountReply->status = status;
        return response;
    }
    if (offset && (state.badRange || status == 200 || status == 416 ||
        (status == 206 && (!received.complete || received.rangeStart != offset ||
         received.etag != validator || (code == CURLE_OK && total != received.length))))) {
        response.restart = true;
        return response;
    }
    const long expected = offset ? 206 : 200;
    const bool success = acceptAnySuccess ? status >= 200 && status < 300 : status == expected;
    if (status && !success)
        throw std::wstring(Tr(L"Сервер вернул HTTP ", L"The server returned HTTP ")) + std::to_wstring(status) + L".";
    if (code != CURLE_OK || !success)
        throw std::wstring(Tr(L"Не удалось получить ответ LunaStore. Код libcurl ",
                              L"Could not contact LunaStore. libcurl error ")) + std::to_wstring(code) + L".";
    return response;
}

std::wstring Http::ResponseLanguage(const std::wstring& url, const Transfer& transfer) const {
    TempFile output(TempDirectory());
    return FromUtf8(Trim(Fetch(url, 64 * 1024, output.file.get(), transfer).language));
}

std::string Http::Get(const std::wstring& url, DWORD limit, const Transfer& transfer) const {
    TempFile output(TempDirectory());
    Fetch(url, limit, output.file.get(), transfer);
    return ReadFileContents(output.file.get(), limit);
}

std::vector<std::string> Http::GetImages(const std::vector<std::wstring>& urls, DWORD limit,
                                          const Transfer& transfer) const {
    std::vector<std::string> images(urls.size());
    if (urls.empty() || WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) return images;

    constexpr size_t parallel = 4;
    std::vector<std::future<void>> workers;
    for (size_t worker = 0; worker < (std::min)(parallel, urls.size()); ++worker) {
        workers.push_back(std::async(std::launch::async, [&, worker] {
            for (size_t i = worker; i < urls.size(); i += parallel) {
                if (WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) break;
                try {
                    TempFile output(TempDirectory());
                    Fetch(urls[i], limit, output.file.get(), transfer, {}, 0, {}, true);
                    images[i] = ReadFileContents(output.file.get(), limit);
                } catch (const std::wstring&) {
                    // A failed image must not discard the rest of the batch.
                }
            }
        }));
    }
    for (auto& worker : workers) worker.get();
    return images;
}

std::string Http::PostJson(const std::wstring& url, const std::string& body, DWORD limit,
                           const Transfer& transfer) const {
    TempFile output(TempDirectory());
    Fetch(url, limit, output.file.get(), transfer, body, 0, {}, false, nullptr, AccountMethod::Post);
    return ReadFileContents(output.file.get(), limit);
}

JsonReply Http::AccountJson(AccountMethod method, const std::wstring& url, const std::string& body,
                            const Transfer& transfer, const std::string& access, DWORD limit) const {
    // Keep token responses in memory and never follow a redirect with credentials.
    JsonReply reply;
    Fetch(url, limit, nullptr, transfer, body, 0, {}, false, &reply, method, access);
    return reply;
}

std::wstring Http::Download(const std::wstring& url, const std::wstring& folder,
                            const std::wstring& fallback, const Transfer& transfer) const {
    TempFile output(folder);
    Response response;
    LONGLONG offset = 0;
    std::string validator, disposition;
    for (;;) {
        WaitForDownload(transfer);
        response = Fetch(url, 0, output.file.get(), transfer, {}, offset, validator);
        if (!response.paused && !response.restart) break;
        if (response.paused) WaitForDownload(transfer);
        offset = response.resumeAt;
        validator = response.validator;
        if (!response.disposition.empty()) disposition = response.disposition;
        if (!offset) disposition.clear();
        // Keep only bytes whose response was validated before the pause.
        ResizeDownload(output.file.get(), offset);
        if (transfer.downloadedKiB)
            InterlockedExchange(transfer.downloadedKiB, static_cast<LONG>((std::min)(offset / 1024,
                static_cast<LONGLONG>((std::numeric_limits<LONG>::max)()))));
        if (transfer.downloadPercent && !offset) InterlockedExchange(transfer.downloadPercent, -1);
    }
    auto name = SafeFilename(AttachmentName(response.disposition.empty() ? disposition : response.disposition));
    if (name.empty()) name = SafeFilename(NameFromUrl(response.finalUrl));
    if (name.empty()) name = SafeFilename(fallback) + L".bin";
    return SaveFile(output, folder, name, transfer.stop);
}

}
