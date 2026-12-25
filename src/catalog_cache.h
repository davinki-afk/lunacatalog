#pragma once

#include "catalog.h"

#include <functional>

namespace luna {

enum class CacheKind { Catalog, Icons, Screenshots, Distributions, Collections, Users };
enum class CacheLifetime { Session = 0, Day = 1, Week = 7, Month = 30, Forever = -1 };

struct CacheSettings {
    CacheLifetime catalog = CacheLifetime::Forever;
    CacheLifetime icons = CacheLifetime::Forever;
    CacheLifetime screenshots = CacheLifetime::Forever;
    CacheLifetime distributions = CacheLifetime::Day;
    CacheLifetime collections = CacheLifetime::Week;
    CacheLifetime users = CacheLifetime::Day;
};

CacheSettings ReadCacheSettings();
void SaveCacheSettings(const CacheSettings& settings);
void PruneCache(bool endSession);
void OptimizeCache(HANDLE stop, const std::function<void(const std::wstring&)>& report);

struct CachedApps {
    bool found = false;
    bool needsRefresh = false;
    std::vector<App> items;
};

struct DownloadRecord {
    enum class State { Queued = 0, Active = 1, Complete = 2, Failed = 3, Canceled = 4 };
    LONGLONG historyId = 0;
    Distribution build = {};
    std::wstring name, folder, file, error, iconUrl, date;
    State state = State::Queued;
};

std::vector<DownloadRecord> ReadDownloadHistory();
void SaveDownloadHistory(DownloadRecord& record);
void DeleteDownloadHistory(const std::vector<LONGLONG>& ids);

std::vector<HomeSection> ReadCachedHome(CatalogLanguage language);
void SaveCachedHome(CatalogLanguage language, const std::vector<HomeSection>& sections, HANDLE stop);
std::vector<Platform> ReadCachedPlatforms(CatalogLanguage language);
void SaveCachedPlatforms(CatalogLanguage language, const std::vector<Platform>& platforms, HANDLE stop);
std::vector<Category> ReadCachedCategories(CatalogLanguage language);
void SaveCachedCategories(CatalogLanguage language, const std::vector<Category>& categories, HANDLE stop);
CachedApps ReadCachedApps(CatalogLanguage language, int category);
void SaveCachedApps(CatalogLanguage language, int category, const std::vector<App>& apps, HANDLE stop);
template<class T>
struct CachedList {
    bool found = false;
    std::vector<T> items;
    bool needsRefresh = false;
};

CachedList<Distribution> ReadCachedDistributions(CatalogLanguage language, int app);
void SaveCachedDistributions(CatalogLanguage language, int app, const std::vector<Distribution>& items, HANDLE stop);
void UpdateCachedDistributionNotes(CatalogLanguage language, int app, const std::vector<Distribution>& items, HANDLE stop);
CachedList<UserCollection> ReadCachedCollections(CatalogLanguage language, int owner, bool own);
void SaveCachedCollections(CatalogLanguage language, int owner, bool own, const std::vector<UserCollection>& items, HANDLE stop);
void InvalidateCachedCollections();
CachedList<UserSearchResult> ReadCachedUsers(CatalogLanguage language, const std::wstring& query);
void SaveCachedUsers(CatalogLanguage language, const std::wstring& query, const std::vector<UserSearchResult>& items, HANDLE stop);

void ReadCachedAppIcons(HANDLE stop,
                        const std::function<bool(const std::wstring&, const std::string&)>& visit);
std::string ReadCachedImage(CacheKind kind, const std::wstring& url, DWORD limit);
void SaveCachedImages(CacheKind kind, const std::vector<std::wstring>& urls,
                      const std::vector<std::string>& images);
void SaveCachedImage(CacheKind kind, const std::wstring& url, const std::string& bytes);

}
