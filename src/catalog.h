#pragma once

#include <memory>

#include "transport.h"
#include "server_config.h"
#include "localization.h"

#include <vector>

namespace luna {

struct Category {
    int id;
    std::wstring name, icon, description, banner;
};

struct Platform {
    std::wstring code, name;
};

std::wstring JoinPlatformCodes(const std::vector<std::wstring>& codes);
std::vector<std::wstring> SplitPlatformCodes(const std::wstring& text);

struct Review {
    std::wstring author, date, text, developerReply;
    int rating = 0;
    bool pending = false;
    int authorId = 0;
};

struct AppBadge {
    std::wstring text;
    COLORREF background, foreground, border;
};

struct App {
    int id = 0;
    std::wstring title, author, version, platforms, description, requirements, icon, slogan;
    std::wstring publisher, developerSite;
    int publisherId = 0;
    int parentAppId = 0;
    int addonCount = -1;
    std::vector<std::wstring> screenshots, platformCodes;
    bool demo = false;
    double price = -1;
    double rating = 0;
    int reviewCount = -1;
    bool reviewsUnavailable = false, allowReviews = true;
    std::vector<Review> reviews;
    std::vector<AppBadge> badges;
};

struct HomeSection {
    enum class Kind { Editorial, Monthly, Category };
    Kind kind;
    int category;
    std::vector<App> apps;
};

enum class DistributionType { File, Program, Installer };

struct Distribution {
    int id;
    std::wstring version, platforms, published, url, notes;
    bool notesKnown = false;
    DistributionType type = DistributionType::File;
    std::wstring archivePath;
    std::wstring language;
    bool languageKnown = false;
};

template<class T>
struct Page {
    std::vector<T> items;
    int count = 0;
    bool hasNext = false;
};

struct AccountNotification {
    std::wstring title, content, type, created;
    bool wasUnread = false;
};

struct AppCollectionMembership {
    bool liked = false;
    std::vector<int> collectionIds;
};

struct UserCollection {
    std::wstring title, description, created, updated;
    int appCount = 0;
    bool isPublic = true, isSystem = false;
    int id = 0, ownerId = 0;
    std::vector<std::wstring> mosaic;
    std::wstring ownerName;
};

struct UserSearchResult {
    int id;
    std::wstring name, avatar, description;
};

struct UserProfile {
    std::wstring name, description, avatar, website, telegram, discord, openvk;
    int appCount = -1;
    std::vector<App> apps;
    std::vector<UserCollection> collections;
    bool collectionsAvailable = false, moreCollections = false;
};

struct AppDetails {
    App app;
    std::vector<App> addonPreview;
    std::vector<Distribution> builds;
    std::wstring detailsError, buildsError;
};

struct AccountIdentity {
    std::wstring name, avatar;
};

struct AccountSession {
    std::string access, refresh;

    explicit operator bool() const { return !access.empty() && !refresh.empty(); }
};

struct LoginResult {
    enum class State { Failed, SignedIn, CodeRequired, InvalidCredentials, RateLimited };
    State state = State::Failed;
    AccountSession session;
};

enum class UpdateSource { LunaStore, GitHub };

struct ClientUpdate {
    std::wstring version, url, sha256;
    bool newer = false;
};

struct DownloadedClientUpdate {
    std::wstring file;
    std::shared_ptr<Handle> lock;
};

ClientUpdate CheckClientUpdate(UpdateSource source, const Transfer& transfer);
DownloadedClientUpdate DownloadClientUpdate(const ClientUpdate& update, const std::wstring& folder,
                                            const Transfer& transfer);

class Store {
public:
    Store() = default;
    explicit Store(CatalogLanguage language) : http_(Locale(language).code) {}
    LoginResult SignIn(const std::wstring& username, const std::wstring& password,
                       const std::wstring& code, const Transfer& transfer) const;
    AccountSession RefreshSession(const std::string& refresh, const Transfer& transfer) const;
    int AccountProfileId(const AccountSession& session, const Transfer& transfer) const;
    AccountIdentity Identity(AccountSession& session, const Transfer& transfer) const;
    std::wstring AccountName(const AccountSession& session, const Transfer& transfer) const;
    void SignOut(const std::string& refresh, const Transfer& transfer) const;
    Review SaveReview(int id, int rating, const std::wstring& text, AccountSession& session,
                      const Transfer& transfer) const;
    bool DeleteReview(int id, AccountSession& session, const Transfer& transfer) const;
    static void CheckHealth(const ServerConfig& server, const Transfer& transfer);
    static std::vector<CatalogLanguage> Languages(const Transfer& transfer);
    std::vector<HomeSection> Home(const Transfer& transfer) const;
    std::vector<Platform> Platforms(const Transfer& transfer) const;
    std::vector<Category> Categories(const Transfer& transfer) const;
    std::vector<App> Apps(int category, const Transfer& transfer) const;
    std::vector<App> Addons(int appId, const Transfer& transfer) const;
    Page<AccountNotification> Notifications(int page, AccountSession& session, const Transfer& transfer) const;
    bool MarkNotificationsRead(AccountSession& session, const Transfer& transfer) const;
    UserProfile Profile(int id, const Transfer& transfer) const;
    std::vector<UserSearchResult> SearchUsers(const std::wstring& query, const Transfer& transfer) const;
    std::vector<UserCollection> PublicCollections(const Transfer& transfer) const;
    AppCollectionMembership CollectionMembership(int appId, AccountSession& session, const Transfer& transfer) const;
    void RemoveAppLike(int appId, AccountSession& session, const Transfer& transfer) const;
    bool IsCollectionOwner(int owner, AccountSession& session, const Transfer& transfer) const;
    void RemoveFromCollection(int collectionId, int appId, AccountSession& session, const Transfer& transfer) const;
    void AddToCollection(int appId, int collectionId, AccountSession& session, const Transfer& transfer) const;
    int CollectionOwner(AccountSession& session, const Transfer& transfer) const;
    std::vector<UserCollection> Collections(int owner, AccountSession& session, const Transfer& transfer) const;
    std::vector<App> CollectionApps(int id, AccountSession& session, const Transfer& transfer) const;
    AppDetails Details(int id, const Transfer& transfer, const std::vector<Distribution>* cached = nullptr) const;
    std::vector<Distribution> Builds(int id, const Transfer& transfer) const;
    void LoadBuildNotes(int id, std::vector<Distribution>& builds, const Transfer& transfer) const;
    static constexpr DWORD BannerLimit = 2 * 1024 * 1024;
    static constexpr DWORD IconLimit = 512 * 1024;
    static constexpr DWORD ScreenshotLimit = 8 * 1024 * 1024;
    std::string Banner(const std::wstring& url, const Transfer& transfer) const;
    std::string Icon(const std::wstring& url, const Transfer& transfer) const;
    std::vector<std::string> Icons(const std::vector<std::wstring>& urls, const Transfer& transfer) const;
    std::vector<std::string> Screenshots(const std::vector<std::wstring>& urls, const Transfer& transfer) const;
    std::string Screenshot(const std::wstring& url, const Transfer& transfer) const;
    std::wstring Download(const Distribution& build, const std::wstring& folder,
                          const Transfer& transfer) const;

private:
    JsonReply AccountRequest(AccountMethod method, const std::wstring& url, AccountSession& session,
                             const Transfer& transfer) const;
    std::string ReadCollectionJson(const std::wstring& url, AccountSession& session, const Transfer& transfer) const;
    JsonReply ChangeReview(AccountMethod method, int id, const std::string& body,
                           AccountSession& session, const Transfer& transfer) const;
    Http http_;
};

}
