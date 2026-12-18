#pragma once

#include <string>

namespace luna {

struct ServerConfig {
    std::wstring api = L"https://api.lunastore.app/v3/";
    std::wstring website;
    std::wstring caFile;
    bool nativeCa = true;

    bool AllowsHttp() const;
    bool HasValidCertificateSettings() const;

    bool operator==(const ServerConfig& other) const {
        return api == other.api && website == other.website &&
            caFile == other.caFile && nativeCa == other.nativeCa;
    }

    std::wstring Website() const;
};

bool ParseServerConfig(const std::wstring& api, const std::wstring& website, ServerConfig& config);
bool IsServerHttpUrl(const std::wstring& url, const ServerConfig& config);
ServerConfig ReadServerConfig();
bool SaveServerConfig(const ServerConfig& config);

// All workers in a process use the same instance, including while settings are edited.
const ServerConfig& ActiveServer();
const std::wstring& ServerNamespace();
std::wstring ApplicationLink(int id);

}
