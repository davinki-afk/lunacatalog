#include "server_config.h"
#include "localization.h"

#include <windows.h>
#include <wincrypt.h>
#include <algorithm>

namespace luna {
namespace {

const wchar_t* const SettingsKey = L"Software\\LunaCatalog";
const wchar_t* const ServerValue = L"ServerConfig";

std::wstring Trim(std::wstring text) {
    const auto first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return {};
    return text.substr(first, text.find_last_not_of(L" \t\r\n") - first + 1);
}

std::wstring HttpRoot(std::wstring input) {
    auto url = Trim(std::move(input));
    if (url.empty() || url.size() > 512) return {};
    if (url.find(L"://") == std::wstring::npos) url.insert(0, L"https://");
    const bool https = _wcsnicmp(url.c_str(), L"https://", 8) == 0;
    const size_t scheme = https ? 8 : 7;
    if ((!https && _wcsnicmp(url.c_str(), L"http://", 7) != 0) ||
        url.find_first_of(L"@?#\\") != std::wstring::npos || url.find(L'\0') != std::wstring::npos)
        return {};

    const auto slash = url.find(L'/', scheme);
    auto authority = url.substr(scheme, slash == std::wstring::npos ? slash : slash - scheme);
    auto path = slash == std::wstring::npos ? std::wstring{} : url.substr(slash);
    if (authority.empty()) return {};

    const bool ipv6 = authority.front() == L'[';
    const auto bracket = ipv6 ? authority.find(L']') : std::wstring::npos;
    const auto portStart = ipv6 ? (bracket == std::wstring::npos ? bracket : bracket + 1) : authority.find(L':');
    if (ipv6 && (bracket == std::wstring::npos || bracket < 3)) return {};
    if (portStart < authority.size()) {
        if (authority[portStart] != L':') return {};
        const auto portText = authority.substr(portStart + 1);
        if (portText.empty() || portText.size() > 5 || portText.find_first_not_of(L"0123456789") != std::wstring::npos)
            return {};
        const auto port = std::stoi(portText);
        if (port < 1 || port > 65535) return {};
        authority.resize(portStart);
        if (port != (https ? 443 : 80)) authority += L":" + std::to_wstring(port);
    }
    const auto host = authority.substr(0, portStart);
    if (host.empty()) return {};
    if (ipv6) {
        const auto address = host.substr(1, host.size() - 2);
        if (address.find(L':') == std::wstring::npos ||
            address.find_first_not_of(L"0123456789abcdefABCDEF:.") != std::wstring::npos)
            return {};
    } else if (host.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") !=
               std::wstring::npos || host.find_first_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") ==
               std::wstring::npos) {
        return {};
    }
    if (path.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~/") !=
        std::wstring::npos || path.find(L"//") != std::wstring::npos) return {};
    if (path.empty() || path.back() != L'/') path += L'/';
    if (path.find(L"/./") != std::wstring::npos || path.find(L"/../") != std::wstring::npos) return {};

    std::transform(authority.begin(), authority.end(), authority.begin(), [](wchar_t c) {
        return c >= L'A' && c <= L'Z' ? c + (L'a' - L'A') : c;
    });
    return (https ? L"https://" : L"http://") + authority + path;
}

std::wstring NamespaceFor(const std::wstring& api) {
    // The digest is a stable filename suffix, not a credential or a key.
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    BYTE digest[20] = {};
    DWORD size = sizeof(digest);
    const bool ok = CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT) &&
                    CryptCreateHash(provider, CALG_SHA1, 0, 0, &hash) &&
                    CryptHashData(hash, reinterpret_cast<const BYTE*>(api.data()),
                                  static_cast<DWORD>(api.size() * sizeof(wchar_t)), 0) &&
                    CryptGetHashParam(hash, HP_HASHVAL, digest, &size, 0) && size == sizeof(digest);
    if (hash) CryptDestroyHash(hash);
    if (provider) CryptReleaseContext(provider, 0);
    if (!ok) throw std::wstring(Tr(L"Не удалось определить профиль сервера.", L"Could not identify the server profile."));
    const wchar_t* const hex = L"0123456789abcdef";
    std::wstring suffix = L"-";
    for (const BYTE byte : digest) {
        suffix += hex[byte >> 4];
        suffix += hex[byte & 15];
    }
    return suffix;
}

}

bool ServerConfig::AllowsHttp() const {
    return api.compare(0, 7, L"http://") == 0 || website.compare(0, 7, L"http://") == 0;
}

bool ServerConfig::HasValidCertificateSettings() const {
    return api.compare(0, 7, L"http://") == 0 || nativeCa || !caFile.empty();
}

bool IsServerHttpUrl(const std::wstring& url, const ServerConfig& config) {
    return _wcsnicmp(url.c_str(), L"https://", 8) == 0 ||
        (config.AllowsHttp() && _wcsnicmp(url.c_str(), L"http://", 7) == 0);
}

std::wstring ServerConfig::Website() const {
    if (!website.empty()) return website;
    return api == ServerConfig{}.api ? L"https://lunastore.app/" : L"";
}

bool ParseServerConfig(const std::wstring& api, const std::wstring& website, ServerConfig& config) {
    auto base = HttpRoot(api);
    if (base.empty()) return false;
    const auto path = base.find(L'/', base.find(L"://") + 3);
    if (base.size() - path < 4 || base.compare(base.size() - 4, 4, L"/v3/") != 0)
        base += L"v3/";
    auto frontend = HttpRoot(website);
    if (base.size() > 512 || frontend.size() > 512 || (frontend.empty() && !Trim(website).empty()))
        return false;
    config.api = std::move(base);
    config.website = std::move(frontend);
    return true;
}

bool ParseProxyConfig(ProxyType type, const std::wstring& address, ServerConfig& config) {
    if (type == ProxyType::Automatic || type == ProxyType::Direct) {
        config.proxyType = type;
        config.proxyAddress.clear();
        return true;
    }
    if (type != ProxyType::Http && type != ProxyType::Socks5) return false;
    const auto value = Trim(address);
    if (value.empty() || value.find_first_of(L"/\\@?# \t\r\n") != std::wstring::npos) return false;
    const auto portStart = value.front() == L'[' ? value.find(L':', value.find(L']')) : value.find(L':');
    if (portStart == std::wstring::npos || portStart + 1 == value.size() ||
        HttpRoot(L"http://" + value).empty()) return false;
    config.proxyType = type;
    config.proxyAddress = value;
    return true;
}

ServerConfig ReadServerConfig() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, SettingsKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return {};
    wchar_t text[4096] = {};
    DWORD size = sizeof(text), type = 0;
    const auto status = RegQueryValueExW(key, ServerValue, nullptr, &type, reinterpret_cast<BYTE*>(text), &size);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS || type != REG_SZ || size < sizeof(wchar_t) || size % sizeof(wchar_t)) return {};
    text[size / sizeof(wchar_t) - 1] = L'\0';
    const std::wstring value = text;
    const auto split = value.find(L'\n');
    if (split == std::wstring::npos) return {};
    ServerConfig config;
    const auto second = value.find(L'\n', split + 1);
    if (!ParseServerConfig(value.substr(0, split), value.substr(split + 1, second - split - 1), config)) return {};
    if (second != std::wstring::npos) {
        const auto third = value.find(L'\n', second + 1);
        if (third == std::wstring::npos) return {};
        const auto native = value.substr(second + 1, third - second - 1);
        if (native != L"0" && native != L"1") return {};
        config.nativeCa = native == L"1";
        const auto fourth = value.find(L'\n', third + 1);
        config.caFile = value.substr(third + 1, fourth - third - 1);
        if (!config.HasValidCertificateSettings()) return {};
        if (fourth != std::wstring::npos) {
            const auto fifth = value.find(L'\n', fourth + 1);
            const auto type = value.substr(fourth + 1, fifth - fourth - 1);
            if (fifth != std::wstring::npos && type.size() == 1 && type[0] >= L'0' && type[0] <= L'3')
                ParseProxyConfig(static_cast<ProxyType>(type[0] - L'0'), value.substr(fifth + 1), config);
        }
    }
    return config;
}

bool SaveServerConfig(const ServerConfig& config) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, SettingsKey, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    const auto text = config.api + L"\n" + config.website + L"\n" +
        (config.nativeCa ? L"1" : L"0") + L"\n" + config.caFile + L"\n" +
        std::to_wstring(static_cast<int>(config.proxyType)) + L"\n" + config.proxyAddress;
    const auto status = RegSetValueExW(key, ServerValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()),
                                       static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

const ServerConfig& ActiveServer() {
    static const auto config = ReadServerConfig();
    return config;
}

const std::wstring& ServerNamespace() {
    static const auto suffix = ActiveServer().api == ServerConfig{}.api
        ? std::wstring{} : NamespaceFor(ActiveServer().api);
    return suffix;
}

std::wstring ApplicationLink(int id) {
    const auto website = ActiveServer().Website();
    return website.empty() ? ActiveServer().api + L"apps/" + std::to_wstring(id) + L"/" :
        website + L"app.php?id=" + std::to_wstring(id);
}

}
