#pragma once

#include <string>

namespace luna {

enum class ProxyType { Automatic, Direct, Http, Socks5 };

struct ServerConfig {
    std::wstring api = L"https://api.lunastore.app/v3/";
    std::wstring website;
    std::wstring caFile;
    bool nativeCa = true;
    ProxyType proxyType = ProxyType::Automatic;
    std::wstring proxyAddress;

    bool AllowsHttp() const;
    bool HasValidCertificateSettings() const;

    bool operator==(const ServerConfig& other) const {
        return api == other.api && website == other.website &&
            caFile == other.caFile && nativeCa == other.nativeCa &&
            proxyType == other.proxyType && proxyAddress == other.proxyAddress;
    }

    std::wstring Website() const;
};

bool ParseServerConfig(const std::wstring& api, const std::wstring& website, ServerConfig& config);
bool ParseProxyConfig(ProxyType type, const std::wstring& address, ServerConfig& config);
bool IsServerHttpUrl(const std::wstring& url, const ServerConfig& config);
ServerConfig ReadServerConfig();
bool SaveServerConfig(const ServerConfig& config);

// All workers in a process use the same instance, including while settings are edited.
const ServerConfig& ActiveServer();
const std::wstring& ServerNamespace();
std::wstring ApplicationLink(int id);

}
