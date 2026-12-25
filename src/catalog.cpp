#include "catalog.h"
#include "localization.h"
#include "json.hpp"
#include "../res/version.h"

#include <algorithm>
#include <array>
#include <wincrypt.h>
#include <shlwapi.h>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace luna {
namespace {

using Json = nlohmann::json;

const std::wstring& ApiBase() { return ActiveServer().api; }
const DWORD JsonLimit = 8 * 1024 * 1024;

std::wstring String(const Json& item, const char* field) {
    const auto value = item.find(field);
    return value != item.end() && value->is_string() ? FromUtf8(value->get_ref<const std::string&>()) : L"";
}

Review ReadReview(const Json& item) {
    const auto author = item.find("user");
    const int rating = item.at("rating").get<int>();
    return {author == item.end() ? L"" : String(*author, "username"), String(item, "created_at"),
            String(item, "text"), String(item, "developer_reply"),
            (std::max)(0, (std::min)(5, rating)), String(item, "status") == L"pending",
            author != item.end() && author->is_object() ? author->value("id", 0) : 0};
}

AccountSession ReadSession(const Json& data) {
    return {ToUtf8(String(data, "access")), ToUtf8(String(data, "refresh"))};
}

struct ReleaseNotes {
    std::wstring text;
    bool reported = false;
};

ReleaseNotes ReadReleaseNotes(const Json& item) {
    const auto value = item.find("release_description");
    if (value == item.end()) return {};
    if (value->is_null()) return {L"", true};
    if (!value->is_string()) return {};
    return {FromUtf8(value->get_ref<const std::string&>()), true};
}

std::wstring PlatformNames(const Json& item) {
    std::wstring names;
    const auto list = item.find("platforms");
    if (list != item.end() && list->is_array()) {
        for (const auto& platform : *list) {
            const auto name = String(platform, "name");
            if (name.empty()) continue;
            if (!names.empty()) names += L", ";
            names += name;
        }
    }
    const auto single = item.find("platform");
    if (names.empty() && single != item.end()) names = String(*single, "name");
    return names;
}

App ReadApp(const Json& item) {
    App app;
    app.id = item.at("id").get<int>();
    const auto parent = item.find("parent_app_id");
    if (parent != item.end() && parent->is_number_integer()) app.parentAppId = parent->get<int>();
    const auto hasAddons = item.find("has_addons");
    if (hasAddons != item.end() && hasAddons->is_boolean() && !hasAddons->get<bool>()) app.addonCount = 0;
    app.title = String(item, "title");
    if (app.title.empty()) app.title = Tr(L"Приложение ", L"Application ") + std::to_wstring(app.id);
    app.author = String(item, "original_author");
    const auto publisher = item.find("user");
    if (publisher != item.end() && publisher->is_object()) {
        app.publisher = String(*publisher, "username");
        app.publisherId = publisher->value("id", 0);
        if (app.author.empty()) app.author = app.publisher;
    }
    app.version = String(item, "version");
    app.platforms = PlatformNames(item);
    const auto addPlatform = [&](const Json& platform) {
        const auto code = String(platform, "code");
        if (!code.empty()) app.platformCodes.push_back(code);
    };
    const auto platforms = item.find("platforms");
    if (platforms != item.end() && platforms->is_array())
        for (const auto& platform : *platforms) addPlatform(platform);
    const auto platform = item.find("platform");
    if (app.platformCodes.empty() && platform != item.end()) addPlatform(*platform);
    app.description = String(item, "description");
    app.requirements = String(item, "requirements");
    app.icon = String(item, "icon_url");
    app.slogan = String(item, "slogan");
    app.demo = item.value("is_demo", false);
    const auto price = item.find("price");
    if (price != item.end() && price->is_number()) app.price = price->get<double>();
    return app;
}

std::wstring ListUrl(const std::wstring& path, int limit, int offset) {
    return ApiBase() + path + L"?limit=" + std::to_wstring(limit) + L"&offset=" + std::to_wstring(offset);
}

std::wstring AppPath(int id) {
    return L"apps/" + std::to_wstring(id) + L"/";
}

template<class T, class Parser>
Page<T> ReadPage(const Json& data, Parser parse) {
    Page<T> page;
    const auto& results = data.at("results").get_ref<const Json::array_t&>();
    page.count = data.at("count").get<int>();
    const auto& next = data.at("next");
    page.hasNext = !results.empty() && next.is_string() && !next.get_ref<const std::string&>().empty();
    for (const auto& item : results) page.items.push_back(parse(item));
    return page;
}

int ReadId(const std::string& text, size_t position) {
    int id = 0;
    while (position < text.size() && text[position] >= '0' && text[position] <= '9') {
        const int digit = text[position++] - '0';
        if (id > ((std::numeric_limits<int>::max)() - digit) / 10) return 0;
        id = id * 10 + digit;
    }
    return id;
}

std::vector<int> HomeAppIds(const std::string& html, size_t from, size_t to) {
    const std::string link = "href=\"/app.php?id=";
    std::vector<int> ids;
    for (size_t pos = html.find(link, from); pos < to && ids.size() < 24; pos = html.find(link, pos + link.size())) {
        const int id = ReadId(html, pos + link.size());
        if (id && std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
    }
    return ids;
}


}

namespace {

bool ParseReleaseVersion(const std::wstring& label, std::array<unsigned, 4>& version) {
    version = {};
    auto position = label.find_first_not_of(L" \t");
    if (position == std::wstring::npos) return false;
    const auto end = label.find_last_not_of(L" \t") + 1;
    if (label[position] == L'v' || label[position] == L'V') ++position;
    for (auto& part : version) {
        const auto start = position;
        while (position < end && label[position] >= L'0' && label[position] <= L'9') {
            if (part > 99999) return false;
            part = part * 10 + static_cast<unsigned>(label[position++] - L'0');
        }
        if (position == start) return false;
        if (position == end) return true;
        if (label[position++] != L'.') return false;
    }
    return false;
}

const std::string GitHubReleasePath = "/davinki-afk/lunacatalog/releases/";

ServerConfig UpdateServerConfig() {
    ServerConfig config;
    config.proxyType = ActiveServer().proxyType;
    config.proxyAddress = ActiveServer().proxyAddress;
    return config;
}

std::string TextAfter(const std::string& text, const std::string& prefix, char delimiter) {
    const auto position = text.find(prefix);
    if (position == std::string::npos) return {};
    const auto start = position + prefix.size();
    const auto end = text.find(delimiter, start);
    return end == std::string::npos ? std::string{} : text.substr(start, end - start);
}

Json ReadGitHubReleasePage(const Transfer& transfer) {
    const auto url = FromUtf8("https://github.com" + GitHubReleasePath + "latest");
    const auto html = Http({}, UpdateServerConfig()).Get(url, 1024 * 1024, transfer);
    const auto title = TextAfter(html, "property=\"og:title\" content=\"Release ", '"');
    const auto separator = title.find(" · ");
    const auto tag = TextAfter(html, "src=\"https://github.com" + GitHubReleasePath + "expanded_assets/", '"');
    const std::string urlPathCharacters =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._%~";
    if (separator == std::string::npos || tag.empty() || tag == "." || tag == ".." ||
        tag.find_first_not_of(urlPathCharacters) != std::string::npos)
        throw std::wstring(Tr(L"Не удалось прочитать страницу последнего релиза GitHub.",
                              L"Could not read the latest GitHub release page."));

    return Json{{"name", title.substr(0, separator)}, {"tag_name", tag}};
}

Json ReadGitHubReleaseAssets(const std::string& tag, const Transfer& transfer) {
    const auto html = Http({}, UpdateServerConfig()).Get(FromUtf8("https://github.com" + GitHubReleasePath + "expanded_assets/" + tag),
                                 1024 * 1024, transfer);
    const auto prefix = GitHubReleasePath + "download/" + tag + "/";
    const auto link = "href=\"" + prefix;
    auto assets = Json::array();
    for (size_t position = html.find(link); position != std::string::npos;
         position = html.find(link, position + link.size())) {
        const auto start = position + link.size();
        const auto end = html.find('"', start);
        if (end == std::string::npos) break;
        const auto name = html.substr(start, end - start);
        if (name.empty() || name.find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._%~") != std::string::npos) continue;

        std::string digest;
        const auto listEnd = html.find("</li>", end);
        const auto digestStart = html.find("value=\"sha256:", end);
        if (listEnd != std::string::npos && digestStart < listEnd) {
            const auto candidate = TextAfter(html.substr(digestStart, listEnd - digestStart), "value=\"sha256:", '"');
            if (candidate.size() == 64 && candidate.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos)
                digest = "sha256:" + candidate;
        }
        assets.push_back(Json{{"name", name}, {"browser_download_url", "https://github.com" + prefix + name},
                              {"digest", digest}});
    }
    return assets;
}

}

ClientUpdate CheckClientUpdate(UpdateSource source, const Transfer& transfer) {
    const bool github = source == UpdateSource::GitHub;
    Json data;
    bool useGitHubPage = false;
    if (github) {
        const auto reply = Http({}, UpdateServerConfig()).AccountJson(AccountMethod::Get,
            L"https://api.github.com/repos/davinki-afk/lunacatalog/releases/latest", {}, transfer, {}, 1024 * 1024);
        useGitHubPage = reply.status == 403 || reply.status == 429;
        if (useGitHubPage) data = ReadGitHubReleasePage(transfer);
        else if (reply.status == 200) data = Json::parse(reply.body);
        else throw std::wstring(Tr(L"GitHub вернул HTTP ", L"GitHub returned HTTP ")) + std::to_wstring(reply.status);
    } else {
        data = Json::parse(Http({}, UpdateServerConfig()).Get(L"https://api.lunastore.app/v3/apps/959/", 1024 * 1024, transfer));
    }
    ClientUpdate result;
    result.version = String(data, github ? "tag_name" : "version");
    std::array<unsigned, 4> remote = {}, local = {};
    if (github && !ParseReleaseVersion(result.version, remote)) result.version = String(data, "name");
    if (!ParseReleaseVersion(result.version, remote) || !ParseReleaseVersion(LUNACATALOG_VERSION_TEXT, local))
        throw std::wstring(Tr(L"Источник не указал распознаваемый номер версии.",
                              L"The update source returned an unrecognized version."));
    result.newer = remote > local;
    if (!result.newer) return result;

    if (github) {
        if (useGitHubPage) data["assets"] = ReadGitHubReleaseAssets(data.at("tag_name").get<std::string>(), transfer);
        const auto assets = data.find("assets");
        if (assets != data.end() && assets->is_array()) {
            const std::wstring prefix = L"https://github.com/davinki-afk/lunacatalog/releases/download/";
            std::vector<ClientUpdate> executables;
            for (const auto& asset : *assets) {
                const auto name = String(asset, "name");
                const auto url = String(asset, "browser_download_url");
                if (url.compare(0, prefix.size(), prefix) != 0 ||
                    url.find_first_of(L" \t\r\n\\") != std::wstring::npos ||
                    name.size() < 4 || _wcsicmp(name.c_str() + name.size() - 4, L".exe") != 0) continue;
                auto candidate = result;
                candidate.url = url;
                const auto digest = String(asset, "digest");
                if (digest.compare(0, 7, L"sha256:") == 0) candidate.sha256 = digest.substr(7);
                if (_wcsicmp(name.c_str(), L"LunaCatalog-XP-x86-Setup.exe") == 0) return candidate;
                executables.push_back(std::move(candidate));
            }
            if (executables.size() == 1) return executables.front();
        }
    } else {
        const auto base = std::wstring(L"https://api.lunastore.app/v3/");
        for (int offset = 0;;) {
            const auto response = Json::parse(Http({}, UpdateServerConfig()).Get(base + L"apps/959/distributions/?limit=100&offset=" +
                                                        std::to_wstring(offset), JsonLimit, transfer));
            auto page = ReadPage<Json>(response, [](const Json& item) { return item; });
            for (const auto& item : page.items) {
                std::array<unsigned, 4> version = {};
                if (item.value("app", 0) != 959 || !item.value("has_download", false) ||
                    !ParseReleaseVersion(String(item, "version"), version) || version != remote) continue;
                const auto manifest = item.find("lunabox_manifest");
                if (manifest == item.end() || !manifest->is_object() || String(*manifest, "type") != L"installer" ||
                    !String(*manifest, "path").empty()) continue;
                bool supportsXp = false;
                const auto platforms = item.find("platforms");
                if (platforms != item.end() && platforms->is_array())
                    for (const auto& platform : *platforms) supportsXp |= String(platform, "code") == L"windows_xp";
                const int id = item.value("id", 0);
                if (!supportsXp || id <= 0) continue;
                result.url = base + L"distributions/" + std::to_wstring(id) + L"/download/";
                return result;
            }
            if (!page.hasNext) break;
            offset += static_cast<int>(page.items.size());
        }
    }

    throw std::wstring(Tr(L"В выбранном источнике нет подходящего установщика LunaCatalog.",
                          L"The selected source has no compatible LunaCatalog installer."));
}

namespace {

std::wstring InstallerSha256(HANDLE file, HANDLE stop) {
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    if (!CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT) &&
        !CryptAcquireContextW(&provider, nullptr, MS_ENH_RSA_AES_PROV_XP_W, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
        return {};
    std::array<BYTE, 32> digest = {};
    DWORD digestSize = static_cast<DWORD>(digest.size());
    // XP SP3 supports SHA-256 through the AES provider. Some XP-targeted headers hide CALG_SHA_256.
    constexpr ALG_ID sha256 = ALG_CLASS_HASH | ALG_TYPE_ANY | 12;
    bool valid = CryptCreateHash(provider, sha256, 0, 0, &hash) != FALSE;
    if (valid) {
        BYTE bytes[32 * 1024];
        DWORD read = 0;
        for (;;) {
            if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0 ||
                !ReadFile(file, bytes, sizeof(bytes), &read, nullptr)) {
                valid = false;
                break;
            }
            if (!read) break;
            if (!CryptHashData(hash, bytes, read, 0)) {
                valid = false;
                break;
            }
        }
        valid = valid && CryptGetHashParam(hash, HP_HASHVAL, digest.data(), &digestSize, 0) &&
                digestSize == digest.size();
        CryptDestroyHash(hash);
    }
    CryptReleaseContext(provider, 0);
    std::wstring result;
    if (valid) {
        constexpr wchar_t hex[] = L"0123456789abcdef";
        for (auto byte : digest) {
            result += hex[byte >> 4];
            result += hex[byte & 15];
        }
    }
    return result;
}

}

DownloadedClientUpdate DownloadClientUpdate(const ClientUpdate& update, const std::wstring& folder,
                                            const Transfer& transfer) {
    auto file = Http({}, UpdateServerConfig()).Download(update.url, folder, L"LunaCatalog-XP-x86-Setup", transfer);
    auto lock = std::make_shared<Handle>(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                                   OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION info = {};
    DWORD type = 0;
    const bool executable = *lock && GetFileInformationByHandle(lock->get(), &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        _wcsicmp(PathFindExtensionW(file.c_str()), L".exe") == 0 &&
        GetBinaryTypeW(file.c_str(), &type) && type == SCS_32BIT_BINARY;
    const bool verified = executable && (update.sha256.empty() ||
        _wcsicmp(InstallerSha256(lock->get(), transfer.stop).c_str(), update.sha256.c_str()) == 0);
    if (!verified || WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) {
        lock.reset();
        DeleteFileW(file.c_str());
        throw std::wstring(Tr(L"Не удалось проверить скачанный установщик LunaCatalog.",
                              L"Could not verify the downloaded LunaCatalog installer."));
    }
    return {std::move(file), std::move(lock)};
}

void Store::CheckHealth(const ServerConfig& server, const Transfer& transfer) {
    const auto reply = Http({}, server).AccountJson(AccountMethod::Get, server.api + L"health/", {}, transfer);
    if (reply.status != 200)
        throw std::wstring(Tr(L"Сервер вернул HTTP ", L"The server returned HTTP ")) + std::to_wstring(reply.status) + L".";
    const auto data = Json::parse(reply.body, nullptr, false);
    if (String(data, "status") != L"ok")
        throw std::wstring(Tr(L"Ответ не соответствует API LunaStore V3.", L"The response does not match the LunaStore V3 API."));
}

std::vector<CatalogLanguage> Store::Languages(const Transfer& transfer) {
    std::vector<CatalogLanguage> supported;
    for (const auto& locale : CatalogLocales()) {
        if (WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) break;
        try {
            const auto response = Http(locale.code).ResponseLanguage(ApiBase() + L"health/", transfer);
            if (lstrcmpiW(response.c_str(), locale.code) == 0) supported.push_back(locale.language);
        } catch (const std::wstring&) {
            // An unreachable endpoint should leave the documented fallback usable.
            return {};
        }
    }
    return supported;
}

std::vector<HomeSection> Store::Home(const Transfer& transfer) const {
    // The rich storefront publishes section membership in its HTML. Fetch app records through V3.
    using Kind = HomeSection::Kind;
    const auto website = ActiveServer().Website();
    const bool customServer = ActiveServer().api != ServerConfig{}.api || !ActiveServer().website.empty();
    const auto apiHome = [&]() {
        auto page = ReadPage<App>(Json::parse(http_.Get(ListUrl(L"apps/", 24, 0), JsonLimit, transfer)), ReadApp);
        return std::vector<HomeSection>{{Kind::Category, 0, std::move(page.items)}};
    };
    if (website.empty()) return apiHome();
    std::string html;
    try {
        html = http_.Get(website, JsonLimit, transfer);
    } catch (const std::wstring&) {
        if (!customServer || WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) throw;
        return apiHome();
    }
    struct SectionLinks { Kind kind; int category; size_t position; };
    std::vector<SectionLinks> links;
    const auto editorial = html.find("class=\"home_block_other\"");
    const auto monthly = html.find("id=\"top20\"");
    if (editorial != std::string::npos) {
        const std::string categoryLink = "href=\"/category.php?id=";
        const auto href = html.find(categoryLink, editorial);
        const auto end = html.find("</span>", editorial);
        if (href < end) links.push_back({Kind::Editorial, ReadId(html, href + categoryLink.size()), href});
    }
    if (monthly != std::string::npos) links.push_back({Kind::Monthly, 0, monthly});
    const std::string categoryMarker = "id=\"home_cat_";
    for (auto pos = html.find(categoryMarker); pos != std::string::npos;
         pos = html.find(categoryMarker, pos + categoryMarker.size())) {
        const int id = ReadId(html, pos + categoryMarker.size());
        if (id) links.push_back({Kind::Category, id, pos});
    }
    if (links.empty() && customServer) return apiHome();
    if (links.empty()) throw std::wstring(Tr(L"Не удалось прочитать разделы главной страницы LunaStore.", L"Could not read the sections of the LunaStore home page."));

    std::vector<HomeSection> sections;
    std::vector<std::vector<int>> sectionIds;
    std::vector<int> appIds;
    std::unordered_set<int> unique;
    for (size_t i = 0; i < links.size(); ++i) {
        const auto& link = links[i];
        const auto next = i + 1 < links.size() ? links[i + 1].position : html.size();
        auto ids = HomeAppIds(html, link.position, next);
        for (auto id : ids) {
            if (unique.insert(id).second) appIds.push_back(id);
        }
        sections.push_back({link.kind, link.category, {}});
        sectionIds.push_back(std::move(ids));
    }

    std::unordered_map<int, App> apps;
    constexpr size_t batchSize = 12;
    for (size_t start = 0; start < appIds.size(); start += batchSize) {
        auto requests = Json::array();
        for (size_t i = start; i < (std::min)(start + batchSize, appIds.size()); ++i) {
            const int id = appIds[i];
            requests.push_back({{"id", std::to_string(id)}, {"operation", "v3_apps_retrieve"}, {"params", {{"pk", id}}}});
        }
        const auto response = Json::parse(http_.PostJson(ApiBase() + L"batch/",
            Json{{"requests", requests}}.dump(), JsonLimit, transfer));
        const auto& results = response.at("results").get_ref<const Json::array_t&>();
        if (results.size() != requests.size()) throw std::wstring(Tr(L"Неполный ответ пакетного запроса.", L"The batch response was incomplete."));
        for (const auto& result : results) {
            const int status = result.at("status").get<int>();
            if (status == 404) continue;
            App app;
            if (status == 200) app = ReadApp(result.at("body"));
            else if (status == 503 && result.at("body").value("code", "") == "batch_timeout")
                app = ReadApp(Json::parse(http_.Get(ApiBase() + AppPath(std::stoi(result.at("id").get<std::string>())),
                                                  JsonLimit, transfer)));
            else throw std::wstring(Tr(L"Карточка на главной вернула HTTP ", L"The featured application returned HTTP ")) + std::to_wstring(status) + L".";
            apps.emplace(app.id, std::move(app));
        }
    }
    for (size_t i = 0; i < sections.size(); ++i) {
        for (auto id : sectionIds[i]) {
            const auto found = apps.find(id);
            if (found != apps.end()) sections[i].apps.push_back(found->second);
        }
    }
    return sections;
}

std::wstring JoinPlatformCodes(const std::vector<std::wstring>& codes) {
    std::wstring result;
    for (const auto& code : codes) {
        if (!result.empty()) result += L'\n';
        result += code;
    }
    return result;
}

std::vector<std::wstring> SplitPlatformCodes(const std::wstring& text) {
    std::vector<std::wstring> codes;
    for (size_t start = 0; start < text.size();) {
        const auto end = text.find(L'\n', start);
        if (end != start) codes.push_back(text.substr(start, end - start));
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    return codes;
}

std::vector<Platform> Store::Platforms(const Transfer& transfer) const {
    std::vector<Platform> platforms;
    std::unordered_set<std::wstring> codes;
    int count = 0;
    for (int offset = 0;;) {
        const auto data = Json::parse(http_.Get(ListUrl(L"platforms/", 100, offset), JsonLimit, transfer));
        auto page = ReadPage<Platform>(data, [](const Json& item) {
            return Platform{String(item, "code"), String(item, "name")};
        });
        if (offset == 0) count = page.count;
        offset += static_cast<int>(page.items.size());
        if (count != page.count || offset > count || page.hasNext != (offset < count))
            throw std::wstring(Tr(L"Список платформ изменился во время загрузки. Нажмите «Обновить».", L"The platform list changed during loading. Click Refresh."));
        for (auto& platform : page.items) {
            if (platform.code.empty() || platform.code.find_first_of(L"\r\n") != std::wstring::npos ||
                !codes.insert(platform.code).second)
                throw std::wstring(Tr(L"Сервер вернул некорректный список платформ.", L"The server returned an invalid platform list."));
            if (platform.name.empty()) platform.name = platform.code;
            platforms.push_back(std::move(platform));
        }
        if (!page.hasNext) return platforms;
    }
}

std::vector<Category> Store::Categories(const Transfer& transfer) const {
    std::vector<Category> categories;
    int count = 0;
    std::unordered_set<int> ids;
    for (int offset = 0;;) {
        const auto data = Json::parse(http_.Get(ListUrl(L"categories/", 100, offset), JsonLimit, transfer));
        const auto page = ReadPage<Category>(data, [](const Json& item) {
            return Category{item.at("id").get<int>(), String(item, "name"), String(item, "icon_url"),
                            String(item, "description"), String(item, "banner_url")};
        });
        if (offset == 0) count = page.count;
        offset += static_cast<int>(page.items.size());
        if (count != page.count || offset > count || page.hasNext != (offset < count))
            throw std::wstring(Tr(L"Список категорий изменился во время загрузки. Нажмите «Обновить».", L"The category list changed during loading. Click Refresh."));
        for (const auto& category : page.items) {
            if (!ids.insert(category.id).second)
                throw std::wstring(Tr(L"Список категорий изменился во время загрузки. Нажмите «Обновить».", L"The category list changed during loading. Click Refresh."));
        }
        categories.insert(categories.end(), page.items.begin(), page.items.end());
        if (!page.hasNext) return categories;
    }
}

std::vector<App> Store::Addons(int appId, const Transfer& transfer) const {
    const auto path = AppPath(appId) + L"addons/";
    constexpr int pageSize = 100;
    std::vector<App> apps;
    std::unordered_set<int> ids;
    for (int offset = 0;;) {
        auto page = ReadPage<App>(Json::parse(http_.Get(ListUrl(path, pageSize, offset), JsonLimit, transfer)), ReadApp);
        for (auto& app : page.items) {
            if (app.parentAppId <= 0) app.parentAppId = appId;
            if (!ids.insert(app.id).second)
                throw std::wstring(Tr(L"Список аддонов изменился во время загрузки. Нажмите «Обновить».",
                                      L"The add-on list changed during loading. Click Refresh."));
            apps.push_back(std::move(app));
        }
        if (!page.hasNext || WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) return apps;
        offset += static_cast<int>(page.items.size());
    }
}

std::vector<App> Store::Apps(int category, const Transfer& transfer) const {
    const auto path = category == 0 ? L"apps/" : L"categories/" + std::to_wstring(category) + L"/apps/";
    const char* operation = category == 0 ? "v3_apps_list" : "v3_categories_apps_list";
    constexpr int pageSize = 100;
    constexpr int batchSize = 4;
    const auto getPage = [&](int offset) {
        return ReadPage<App>(Json::parse(http_.Get(ListUrl(path, pageSize, offset), JsonLimit, transfer)), ReadApp);
    };

    auto first = getPage(0);
    const int count = first.count;
    std::vector<App> apps;
    std::unordered_set<int> ids;
    const auto append = [&](Page<App> page) {
        const auto expected = (std::min)(pageSize, count - static_cast<int>(apps.size()));
        if (page.count != count || static_cast<int>(page.items.size()) != expected ||
            page.hasNext != (static_cast<int>(apps.size()) + expected < count))
            throw std::wstring(Tr(L"Каталог изменился во время загрузки. Нажмите «Обновить».", L"The catalog changed during loading. Click Refresh."));
        for (auto& app : page.items) {
            if (!ids.insert(app.id).second)
                throw std::wstring(Tr(L"Каталог изменился во время загрузки. Нажмите «Обновить».", L"The catalog changed during loading. Click Refresh."));
            apps.push_back(std::move(app));
        }
    };
    append(std::move(first));

    while (static_cast<int>(apps.size()) < count) {
        const int start = static_cast<int>(apps.size());
        auto requests = Json::array();
        for (int i = 0; i < batchSize && i * pageSize < count - start; ++i) {
            const int offset = start + i * pageSize;
            Json params = {{"limit", pageSize}, {"offset", offset}};
            if (category) params["pk"] = category;
            requests.push_back({{"id", std::to_string(offset)}, {"operation", operation}, {"params", params}});
        }
        if (requests.size() == 1) {
            append(getPage(start));
            break;
        }
        const auto response = Json::parse(http_.PostJson(ApiBase() + L"batch/",
            Json{{"requests", requests}}.dump(), JsonLimit, transfer));
        const auto& results = response.at("results").get_ref<const Json::array_t&>();
        for (const auto& request : requests) {
            const auto& id = request.at("id");
            const auto result = std::find_if(results.begin(), results.end(),
                [&](const Json& item) { return item.at("id") == id; });
            if (result == results.end()) throw std::wstring(Tr(L"Неполный ответ пакетного запроса.", L"The batch response was incomplete."));
            const int status = result->at("status").get<int>();
            if (status == 200) {
                append(ReadPage<App>(result->at("body"), ReadApp));
            } else if (status == 503 && result->at("body").value("code", "") == "batch_timeout") {
                append(getPage(static_cast<int>(apps.size())));
            } else {
                throw std::wstring(Tr(L"Страница каталога вернула HTTP ", L"The catalog page returned HTTP ")) + std::to_wstring(status) + L".";
            }
        }
    }
    return apps;
}

LoginResult Store::SignIn(const std::wstring& username, const std::wstring& password,
                          const std::wstring& code, const Transfer& transfer) const {
    Json credentials = {{"username", ToUtf8(username)}, {"password", ToUtf8(password)}};
    if (!code.empty()) credentials["totp_code"] = ToUtf8(code);
    const auto reply = http_.AccountJson(AccountMethod::Post, ApiBase() + L"auth/token/",
                                             credentials.dump(), transfer);
    using State = LoginResult::State;
    if (reply.status == 429) return {State::RateLimited, {}};
    const auto data = Json::parse(reply.body, nullptr, false);
    if (reply.status == 200) {
        auto session = ReadSession(data);
        if (session) return {State::SignedIn, std::move(session)};
    }
    if (String(data, "code") == L"luna_4000") return {State::CodeRequired, {}};
    if (reply.status == 401) return {State::InvalidCredentials, {}};
    return {};
}

AccountSession Store::RefreshSession(const std::string& refresh, const Transfer& transfer) const {
    const auto reply = http_.AccountJson(AccountMethod::Post, ApiBase() + L"auth/token/refresh/",
                                         Json{{"refresh", refresh}}.dump(), transfer);
    const auto data = Json::parse(reply.body, nullptr, false);
    if (reply.status == 401 || (reply.status == 400 && String(data, "code") == L"token_not_valid"))
        return {};
    auto session = ReadSession(data);
    if (reply.status != 200 || !session)
        throw std::wstring(Tr(L"Не удалось обновить сессию LunaStore.", L"Could not refresh the LunaStore session."));
    return session;
}

int Store::AccountProfileId(const AccountSession& session, const Transfer& transfer) const {
    const auto reply = http_.AccountJson(AccountMethod::Get, ApiBase() + L"me/", {}, transfer, session.access);
    if (reply.status != 200)
        throw std::wstring(Tr(L"Не удалось загрузить профиль. Проверьте вход в аккаунт.",
                              L"Could not load your profile. Check your account session."));
    return Json::parse(reply.body).at("id").get<int>();
}

AccountIdentity Store::Identity(AccountSession& session, const Transfer& transfer) const {
    const auto reply = AccountRequest(AccountMethod::Get, ApiBase() + L"me/", session, transfer);
    if (reply.status != 200)
        throw std::wstring(Tr(L"Не удалось загрузить данные аккаунта.", L"Could not load account information."));
    const auto data = Json::parse(reply.body);
    return {String(data, "username"), String(data, "avatar_url")};
}

std::wstring Store::AccountName(const AccountSession& session, const Transfer& transfer) const {
    const auto reply = http_.AccountJson(AccountMethod::Get, ApiBase() + L"me/", {}, transfer, session.access);
    if (reply.status != 200) return {};
    return String(Json::parse(reply.body, nullptr, false), "username");
}

void Store::SignOut(const std::string& refresh, const Transfer& transfer) const {
    const auto reply = http_.AccountJson(AccountMethod::Post, ApiBase() + L"auth/token/revoke/",
                                             Json{{"refresh", refresh}}.dump(), transfer);
    if (reply.status == 204) return;
    if (reply.status == 401) {
        const auto data = Json::parse(reply.body, nullptr, false);
        if (String(data, "code") == L"token_not_valid") return;
    }
    throw std::wstring(Tr(L"Сервер не подтвердил выход из аккаунта.", L"The server did not confirm sign-out."));
}

JsonReply Store::ChangeReview(AccountMethod method, int id, const std::string& body,
                              AccountSession& session, const Transfer& transfer) const {
    const auto url = ApiBase() + AppPath(id) + L"reviews/me/";
    auto reply = http_.AccountJson(method, url, body, transfer, session.access);
    if (reply.status == 401) {
        session = RefreshSession(session.refresh, transfer);
        if (!session)
            throw std::wstring(Tr(L"Сессия истекла. Войдите в аккаунт снова.", L"Your session expired. Sign in again."));
        reply = http_.AccountJson(method, url, body, transfer, session.access);
    }
    if (reply.status == 403)
        throw std::wstring(Tr(L"LunaStore не разрешает это действие с отзывом.", L"LunaStore does not allow this review action."));
    if (reply.status == 429)
        throw std::wstring(Tr(L"Слишком много запросов. Попробуйте позже.", L"Too many requests. Try again later."));
    return reply;
}

Review Store::SaveReview(int id, int rating, const std::wstring& text, AccountSession& session,
                         const Transfer& transfer) const {
    const auto reply = ChangeReview(AccountMethod::Put, id,
                                    Json{{"rating", rating}, {"text", ToUtf8(text)}}.dump(), session, transfer);
    if (reply.status == 200 || reply.status == 201) return ReadReview(Json::parse(reply.body));
    throw std::wstring(Tr(L"Не удалось сохранить отзыв. Код HTTP ", L"Could not save your review. HTTP ")) +
        std::to_wstring(reply.status);
}

bool Store::DeleteReview(int id, AccountSession& session, const Transfer& transfer) const {
    const auto reply = ChangeReview(AccountMethod::Delete, id, {}, session, transfer);
    if (reply.status == 204) return true;
    if (reply.status == 404) return false;
    throw std::wstring(Tr(L"Не удалось удалить отзыв. Код HTTP ", L"Could not delete your review. HTTP ")) +
        std::to_wstring(reply.status);
}

namespace {

COLORREF BadgeColor(const std::wstring& color, COLORREF fallback) {
    if (color.size() != 7 || color.front() != L'#' ||
        color.find_first_not_of(L"0123456789abcdefABCDEF", 1) != std::wstring::npos)
        return fallback;
    const auto value = std::stoul(color.substr(1), nullptr, 16);
    return RGB((value >> 16) & 255, (value >> 8) & 255, value & 255);
}

App ReadDetailedApp(const Json& data) {
    auto app = ReadApp(data);
    const auto badges = data.find("badges");
    if (badges != data.end() && badges->is_array()) {
        for (const auto& item : *badges) {
            if (!item.is_object()) continue;
            auto name = String(item, "name");
            if (name.empty()) continue;
            const auto style = String(item, "predefined_style");
            if (style == L"editor_choice")
                app.badges.push_back({name, RGB(41, 101, 175), RGB(255, 255, 255), RGB(23, 73, 135)});
            else if (style == L"verified")
                app.badges.push_back({name, RGB(95, 163, 89), RGB(255, 255, 255), RGB(0, 96, 0)});
            else if (style == L"exclusive")
                app.badges.push_back({name, RGB(192, 0, 0), RGB(255, 255, 255), RGB(128, 0, 0)});
            else {
                const auto iconText = String(item, "icon_text");
                if (!iconText.empty()) name = iconText + L" " + name;
                app.badges.push_back({name,
                    BadgeColor(String(item, "bg_color"), GetSysColor(COLOR_BTNFACE)),
                    BadgeColor(String(item, "text_color"), GetSysColor(COLOR_BTNTEXT)),
                    BadgeColor(String(item, "border_color"), GetSysColor(COLOR_BTNSHADOW))});
            }
        }
    }
    app.developerSite = String(data, "developer_site");
    const auto screenshots = data.find("screenshot_urls");
    if (screenshots != data.end() && screenshots->is_array()) {
        for (const auto& url : *screenshots) {
            if (!url.is_string()) continue;
            auto path = FromUtf8(url.get_ref<const std::string&>());
            if (IsServerHttpUrl(path, ActiveServer()) &&
                std::find(app.screenshots.begin(), app.screenshots.end(), path) == app.screenshots.end())
                app.screenshots.push_back(std::move(path));
        }
    }
    app.allowReviews = data.value("allow_reviews", true);
    if (data.contains("rating") && data["rating"].is_number())
        app.rating = (std::max)(0.0, (std::min)(5.0, data["rating"].get<double>()));
    if (data.contains("reviews_count") && data["reviews_count"].is_number_integer())
        app.reviewCount = (std::max)(0, data["reviews_count"].get<int>());

    return app;
}

Distribution ReadDistribution(const Json& item) {
    Distribution build;
    build.id = item.at("id").get<int>();
    build.version = String(item, "version");
    if (build.version.empty()) build.version = Tr(L"Сборка ", L"Build ") + std::to_wstring(build.id);
    build.platforms = PlatformNames(item);
    build.language = String(item, "language");
    build.languageKnown = true;
    build.published = String(item, "published");
    auto notes = ReadReleaseNotes(item);
    build.notes = std::move(notes.text);
    build.notesKnown = notes.reported;
    const auto manifest = item.find("lunabox_manifest");
    if (manifest != item.end() && manifest->is_object()) {
        const auto type = String(*manifest, "type");
        if (type == L"program") build.type = DistributionType::Program;
        if (type == L"installer") build.type = DistributionType::Installer;
        const auto path = manifest->find("path");
        if (path != manifest->end() && !path->is_string() && !path->is_null())
            build.type = DistributionType::File;
        build.archivePath = String(*manifest, "path");
    }
    if (item.value("has_download", false)) build.url = String(item, "download_url");
    return build;
}

Json DetailBatchBody(const Json& response, const char* id, const Http& http,
                     const std::wstring& fallbackUrl, const Transfer& transfer) {
    const auto& results = response.at("results").get_ref<const Json::array_t&>();
    const auto item = std::find_if(results.begin(), results.end(),
        [&](const Json& result) { return result.at("id") == id; });
    if (item == results.end())
        throw std::wstring(Tr(L"Неполный ответ пакетного запроса.", L"The batch response was incomplete."));
    const auto status = item->at("status").get<int>();
    const auto& body = item->at("body");
    if (status == 200) return body;
    if (status == 503 && body.is_object() && body.value("code", "") == "batch_timeout")
        return Json::parse(http.Get(fallbackUrl, JsonLimit, transfer));
    throw std::wstring(Tr(L"Сервер вернул HTTP ", L"The server returned HTTP ")) + std::to_wstring(status) + L".";
}

std::vector<Distribution> ReadBuildPages(const Http& http, const std::wstring& path,
                                         Json data, const Transfer& transfer) {
    std::vector<Distribution> builds;
    for (;;) {
        auto page = ReadPage<Distribution>(data, ReadDistribution);
        for (auto& build : page.items) builds.push_back(std::move(build));
        if (!page.hasNext) return builds;
        data = Json::parse(http.Get(ListUrl(path, 100, static_cast<int>(builds.size())), JsonLimit, transfer));
    }
}

}

static UserCollection ReadCollection(const Json& item) {
    const auto owner = item.find("owner");
    UserCollection collection{String(item, "title"), String(item, "description"),
                              String(item, "created_at"), String(item, "updated_at"),
                              item.value("items_count", 0), item.value("is_public", true), item.value("is_system", false),
                              item.value("id", 0), owner != item.end() && owner->is_object() ? owner->value("id", 0) : 0,
                              {}, owner != item.end() && owner->is_object() ? String(*owner, "username") : L""};
    const auto icons = item.find("mosaic_icons");
    if (icons != item.end() && icons->is_array()) {
        for (const auto& icon : *icons) {
            if (icon.is_string()) collection.mosaic.push_back(FromUtf8(icon.get_ref<const std::string&>()));
            if (collection.mosaic.size() == 4) break;
        }
    }
    return collection;
}

std::vector<UserSearchResult> Store::SearchUsers(const std::wstring& query, const Transfer& transfer) const {
    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    std::wstring parameter = query.empty() ? L"" : L"&q=";
    for (const unsigned char byte : ToUtf8(query)) {
        parameter += L'%';
        parameter += hex[byte >> 4];
        parameter += hex[byte & 15];
    }
    std::vector<UserSearchResult> users;
    for (int offset = 0;;) {
        auto page = ReadPage<UserSearchResult>(Json::parse(http_.Get(
            ListUrl(L"users/", 100, offset) + parameter, JsonLimit, transfer)), [](const Json& item) {
            return UserSearchResult{item.value("id", 0), String(item, "username"),
                                    String(item, "avatar_url"), String(item, "description")};
        });
        for (auto& user : page.items) {
            if (user.id > 0 && !user.name.empty()) users.push_back(std::move(user));
        }
        if (!page.hasNext || WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) return users;
        offset += static_cast<int>(page.items.size());
    }
}

std::vector<UserCollection> Store::PublicCollections(const Transfer& transfer) const {
    std::vector<UserCollection> collections;
    for (int offset = 0;;) {
        auto page = ReadPage<UserCollection>(Json::parse(http_.Get(ListUrl(L"collections/", 100, offset),
                                                                   JsonLimit, transfer)), ReadCollection);
        for (auto& collection : page.items) {
            if (collection.id > 0 && collection.isPublic) collections.push_back(std::move(collection));
        }
        if (!page.hasNext || WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) return collections;
        offset += static_cast<int>(page.items.size());
    }
}

JsonReply Store::AccountRequest(AccountMethod method, const std::wstring& url, AccountSession& session,
                                      const Transfer& transfer) const {
    auto reply = http_.AccountJson(method, url, {}, transfer, session.access, JsonLimit);
    if (reply.status == 401 && session) {
        session = RefreshSession(session.refresh, transfer);
        if (session)
            reply = http_.AccountJson(method, url, {}, transfer, session.access, JsonLimit);
    }
    if (reply.status == 401)
        throw std::wstring(Tr(L"Сессия истекла. Войдите в аккаунт снова.", L"Your session expired. Sign in again."));
    return reply;
}

Page<AccountNotification> Store::Notifications(int page, AccountSession& session, const Transfer& transfer) const {
    if (!session) throw std::wstring(Tr(L"Войдите в аккаунт.", L"Sign in to your account."));
    const auto url = ApiBase() + L"me/notifications/?limit=20&page=" + std::to_wstring(page);
    const auto reply = AccountRequest(AccountMethod::Get, url, session, transfer);
    if (reply.status == 429)
        throw std::wstring(Tr(L"Слишком много запросов. Попробуйте позже.", L"Too many requests. Try again later."));
    if (reply.status == 503)
        throw std::wstring(Tr(L"Уведомления временно недоступны.", L"Notifications are temporarily unavailable."));
    if (reply.status != 200)
        throw std::wstring(Tr(L"Не удалось загрузить уведомления.", L"Could not load notifications."));
    return ReadPage<AccountNotification>(Json::parse(reply.body), [](const Json& item) {
        return AccountNotification{String(item, "title"), String(item, "content"),
                                   String(item, "type"), String(item, "created_at"), String(item, "read_at").empty()};
    });
}

bool Store::MarkNotificationsRead(AccountSession& session, const Transfer& transfer) const {
    if (!session) throw std::wstring(Tr(L"Войдите в аккаунт.", L"Sign in to your account."));
    const auto reply = AccountRequest(AccountMethod::Post, ApiBase() + L"me/notifications/mark-all-read/", session, transfer);
    if (reply.status != 204)
        throw std::wstring(Tr(L"Сервер не подтвердил прочтение уведомлений.",
                              L"The server did not confirm that notifications were read."));
    return true;
}

std::string Store::ReadCollectionJson(const std::wstring& url, AccountSession& session,
                                      const Transfer& transfer) const {
    const auto reply = AccountRequest(AccountMethod::Get, url, session, transfer);
    if (reply.status != 200)
        throw std::wstring(Tr(L"Не удалось загрузить коллекции.", L"Could not load collections."));
    return reply.body;
}

std::vector<App> Store::CollectionApps(int id, AccountSession& session, const Transfer& transfer) const {
    const auto path = L"collections/" + std::to_wstring(id) + L"/apps/";
    std::vector<App> apps;
    for (int offset = 0;;) {
        auto page = ReadPage<App>(Json::parse(ReadCollectionJson(ListUrl(path, 100, offset), session, transfer)), ReadApp);
        for (auto& app : page.items) apps.push_back(std::move(app));
        if (!page.hasNext || WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) return apps;
        offset += static_cast<int>(page.items.size());
    }
}

AppCollectionMembership Store::CollectionMembership(int appId, AccountSession& session, const Transfer& transfer) const {
    const auto reply = AccountRequest(AccountMethod::Get, ApiBase() + AppPath(appId), session, transfer);
    if (reply.status != 200)
        throw std::wstring(Tr(L"Не удалось проверить, в каких коллекциях есть приложение.",
                              L"Could not check the application's collection membership."));
    const auto data = Json::parse(reply.body);
    return {data.at("is_liked").get<bool>(), data.at("collection_ids").get<std::vector<int>>()};
}

void Store::RemoveAppLike(int appId, AccountSession& session, const Transfer& transfer) const {
    const auto reply = AccountRequest(AccountMethod::Delete, ApiBase() + L"me/likes/" + std::to_wstring(appId) + L"/",
                                      session, transfer);
    if (reply.status != 204 && reply.status != 200)
        throw std::wstring(Tr(L"Не удалось убрать приложение из «Понравившихся». HTTP ",
                              L"Could not remove the application from Liked apps. HTTP ")) + std::to_wstring(reply.status);
}

bool Store::IsCollectionOwner(int owner, AccountSession& session, const Transfer& transfer) const {
    const auto reply = AccountRequest(AccountMethod::Get, ApiBase() + L"me/", session, transfer);
    if (reply.status != 200)
        throw std::wstring(Tr(L"Не удалось проверить владельца коллекции.", L"Could not verify collection ownership."));
    return Json::parse(reply.body).at("id").get<int>() == owner;
}

void Store::RemoveFromCollection(int collectionId, int appId, AccountSession& session, const Transfer& transfer) const {
    const auto path = L"collections/" + std::to_wstring(collectionId) + L"/apps/" + std::to_wstring(appId) + L"/";
    const auto reply = AccountRequest(AccountMethod::Delete, ApiBase() + path, session, transfer);
    if (reply.status != 204 && reply.status != 200)
        throw std::wstring(Tr(L"Не удалось удалить приложение из коллекции. HTTP ",
                              L"Could not remove the application from the collection. HTTP ")) + std::to_wstring(reply.status);
}

void Store::AddToCollection(int appId, int collectionId, AccountSession& session, const Transfer& transfer) const {
    if (!session) throw std::wstring(Tr(L"Войдите в аккаунт.", L"Sign in to your account."));
    const auto app = std::to_wstring(appId) + L"/";
    const auto path = collectionId > 0 ? L"collections/" + std::to_wstring(collectionId) + L"/apps/" + app :
                                         L"me/likes/" + app;
    const auto reply = AccountRequest(AccountMethod::Put, ApiBase() + path, session, transfer);
    if (reply.status != 200)
        throw std::wstring(Tr(L"Не удалось добавить приложение в коллекцию. HTTP ",
                              L"Could not add the application to the collection. HTTP ")) + std::to_wstring(reply.status);
}

int Store::CollectionOwner(AccountSession& session, const Transfer& transfer) const {
    if (!session) throw std::wstring(Tr(L"Войдите в аккаунт.", L"Sign in to your account."));
    const auto owner = Json::parse(ReadCollectionJson(ApiBase() + L"me/", session, transfer)).at("id").get<int>();
    if (owner <= 0) throw std::wstring(Tr(L"Не удалось определить владельца коллекций.",
                                         L"Could not determine the collection owner."));
    return owner;
}

std::vector<UserCollection> Store::Collections(int owner, AccountSession& session, const Transfer& transfer) const {
    if (!owner) owner = CollectionOwner(session, transfer);

    std::vector<UserCollection> collections;
    const auto filter = L"&user_id=" + std::to_wstring(owner);
    for (int offset = 0;;) {
        const auto page = ReadPage<UserCollection>(Json::parse(ReadCollectionJson(ListUrl(L"collections/", 100, offset) + filter, session, transfer)), ReadCollection);
        collections.insert(collections.end(), page.items.begin(), page.items.end());
        if (!page.hasNext || WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) return collections;
        offset += static_cast<int>(page.items.size());
    }
}

UserProfile Store::Profile(int id, const Transfer& transfer) const {
    const auto requests = Json::array({
        {{"id", "profile"}, {"operation", "v3_users_retrieve"}, {"params", {{"pk", id}}}},
        {{"id", "apps"}, {"operation", "v3_apps_list"},
         {"params", {{"author", id}, {"limit", 5}, {"offset", 0}}}},
        {{"id", "collections"}, {"operation", "v3_collections_list"},
         {"params", {{"user_id", id}, {"limit", 20}, {"offset", 0}}}}
    });
    const auto response = Json::parse(http_.PostJson(ApiBase() + L"batch/",
                                      Json{{"requests", requests}}.dump(), JsonLimit, transfer));
    const auto& results = response.at("results").get_ref<const Json::array_t&>();
    const auto read = [&](const char* id) -> const Json* {
        for (const auto& result : results)
            if (result.at("id") == id && result.at("status") == 200) return &result.at("body");
        return nullptr;
    };
    const auto* user = read("profile");
    if (!user || user->value("id", 0) != id)
        throw std::wstring(Tr(L"Не удалось загрузить профиль пользователя.", L"Could not load the user profile."));

    UserProfile profile;
    profile.name = String(*user, "username");
    profile.description = String(*user, "description");
    profile.avatar = String(*user, "avatar_url");
    profile.website = String(*user, "website");
    profile.telegram = String(*user, "telegram");
    profile.discord = String(*user, "discord");
    profile.openvk = String(*user, "openvk");
    if (const auto* apps = read("apps")) {
        auto page = ReadPage<App>(*apps, ReadApp);
        profile.appCount = page.count;
        profile.apps = std::move(page.items);
    }
    if (const auto* collections = read("collections")) {
        auto page = ReadPage<UserCollection>(*collections, ReadCollection);
        profile.collectionsAvailable = true;
        profile.moreCollections = page.hasNext;
        profile.collections = std::move(page.items);
    }
    return profile;
}

AppDetails Store::Details(int id, const Transfer& transfer, const std::vector<Distribution>* cached) const {
    const Json firstPage = {{"pk", id}, {"limit", 100}, {"offset", 0}};
    auto requests = Json::array({
        {{"id", "details"}, {"operation", "v3_apps_retrieve"}, {"params", {{"pk", id}}}},
        {{"id", "reviews"}, {"operation", "v3_apps_reviews_list"}, {"params", firstPage}}
    });
    if (!cached)
        requests.push_back({{"id", "builds"}, {"operation", "v3_apps_distributions_list"}, {"params", firstPage}});
    const auto batch = Json::parse(http_.PostJson(ApiBase() + L"batch/",
                                      Json{{"requests", requests}}.dump(), JsonLimit, transfer));
    const auto path = AppPath(id);
    const auto read = [&](auto work) -> std::wstring {
        try {
            work();
            return {};
        } catch (const std::wstring& error) {
            if (WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) throw;
            return error;
        } catch (const Json::exception&) {
            return Tr(L"Не удалось прочитать данные LunaStore.", L"Could not read LunaStore data.");
        }
    };

    AppDetails result;
    result.detailsError = read([&] {
        result.app = ReadDetailedApp(DetailBatchBody(batch, "details", http_, ApiBase() + path, transfer));
    });
    if (result.detailsError.empty() && result.app.parentAppId <= 0 && result.app.addonCount < 0) {
        read([&] {
            constexpr int previewSize = 4;
            auto page = ReadPage<App>(Json::parse(http_.Get(ListUrl(path + L"addons/", previewSize, 0),
                                                             JsonLimit, transfer)), ReadApp);
            if (page.items.size() > previewSize) page.items.resize(previewSize);
            for (auto& addon : page.items)
                if (addon.parentAppId <= 0) addon.parentAppId = id;
            result.app.addonCount = page.count;
            result.addonPreview = std::move(page.items);
        });
    }
    if (result.detailsError.empty() && result.app.reviewCount != 0) {
        const auto reviewsPath = path + L"reviews/";
        result.app.reviewsUnavailable = !read([&] {
            auto data = DetailBatchBody(batch, "reviews", http_, ListUrl(reviewsPath, 100, 0), transfer);
            for (;;) {
                auto page = ReadPage<Review>(data, ReadReview);
                if (result.app.reviewCount < 0) result.app.reviewCount = page.count;
                for (auto& review : page.items) result.app.reviews.push_back(std::move(review));
                if (!page.hasNext) break;
                data = Json::parse(http_.Get(ListUrl(reviewsPath, 100,
                    static_cast<int>(result.app.reviews.size())), JsonLimit, transfer));
            }
        }).empty();
    }
    if (cached) {
        result.builds = *cached;
    } else {
        const auto buildsPath = path + L"distributions/";
        result.buildsError = read([&] {
            result.builds = ReadBuildPages(http_, buildsPath,
                DetailBatchBody(batch, "builds", http_, ListUrl(buildsPath, 100, 0), transfer), transfer);
        });
    }
    return result;
}

std::vector<Distribution> Store::Builds(int id, const Transfer& transfer) const {
    const auto path = AppPath(id) + L"distributions/";
    auto builds = ReadBuildPages(http_, path, Json::parse(http_.Get(ListUrl(path, 100, 0), JsonLimit, transfer)),
                                 transfer);
    LoadBuildNotes(id, builds, transfer);
    return builds;
}

void Store::LoadBuildNotes(int id, std::vector<Distribution>& builds, const Transfer& transfer) const {
    std::unordered_map<int, Distribution*> missingNotes;
    for (auto& build : builds)
        if (!build.notesKnown) missingNotes.emplace(build.id, &build);

    // Check the documented V2 field for builds whose V3 records omit it.
    const auto notesUrl = ApiBase().substr(0, ApiBase().size() - 3) + L"method/v2/distribution/by_app/?app_id=" +
                          std::to_wstring(id) + L"&limit=100&offset=";
    try {
        for (int offset = 0; !missingNotes.empty();) {
            const auto data = Json::parse(http_.Get(notesUrl + std::to_wstring(offset), JsonLimit, transfer));
            const auto page = ReadPage<std::pair<int, ReleaseNotes>>(data, [](const Json& item) {
                return std::make_pair(item.at("id").get<int>(), ReadReleaseNotes(item));
            });
            for (const auto& note : page.items) {
                if (!note.second.reported) continue;
                const auto found = missingNotes.find(note.first);
                if (found == missingNotes.end()) continue;
                found->second->notes = note.second.text;
                found->second->notesKnown = true;
                missingNotes.erase(found);
            }
            if (!page.hasNext) break;
            offset += static_cast<int>(page.items.size());
        }
    } catch (const std::wstring&) {
        if (WaitForSingleObject(transfer.stop, 0) == WAIT_OBJECT_0) throw;
    } catch (const Json::exception&) {
        // Keep the downloadable builds when release notes cannot be decoded.
    }
}

std::string Store::Banner(const std::wstring& url, const Transfer& transfer) const {
    return http_.Get(url, BannerLimit, transfer);
}

std::string Store::Icon(const std::wstring& url, const Transfer& transfer) const {
    return http_.Get(url, IconLimit, transfer);
}

std::vector<std::string> Store::Icons(const std::vector<std::wstring>& urls,
                                      const Transfer& transfer) const {
    return http_.GetImages(urls, IconLimit, transfer);
}

std::vector<std::string> Store::Screenshots(const std::vector<std::wstring>& urls,
                                            const Transfer& transfer) const {
    return http_.GetImages(urls, ScreenshotLimit, transfer);
}

std::string Store::Screenshot(const std::wstring& url, const Transfer& transfer) const {
    return http_.Get(url, ScreenshotLimit, transfer);
}

std::wstring Store::Download(const Distribution& build, const std::wstring& folder,
                             const Transfer& transfer) const {
    return http_.Download(build.url, folder, L"LunaStore-" + std::to_wstring(build.id), transfer);
}

}
