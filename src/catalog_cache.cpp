#include "catalog_cache.h"
#include "localization.h"
#include "sqlite3.h"
#include "json.hpp"

#include <shlobj.h>
#include <algorithm>

namespace luna {
namespace {

void Check(int result) {
    if (result != SQLITE_OK) throw std::wstring(Tr(L"Не удалось прочитать или записать кэш каталога.", L"Could not read or write the catalog cache."));
}

std::wstring CacheFolder() {
    wchar_t root[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, root)))
        throw std::wstring(Tr(L"Не удалось найти папку локальных данных.", L"Could not find the local data folder."));
    return std::wstring(root) + L"\\LunaCatalog";
}

std::wstring CacheFile(const std::wstring& folder, CatalogLanguage language) {
    const auto base = folder + L"\\catalog" + ServerNamespace();
    return language == CatalogLanguage::Russian ? base + L".sqlite3" :
        base + L"-" + Locale(language).code + L".sqlite3";
}

enum class Storage { Media, Directory, Downloads };

std::wstring SplitFile(Storage storage) {
    const auto name = storage == Storage::Media ? L"media" : storage == Storage::Directory ? L"directory" : L"downloads";
    return CacheFolder() + L"\\" + name + ServerNamespace() + L".sqlite3";
}

struct Database {
    sqlite3* db = nullptr;

    ~Database() { sqlite3_close(db); }

    void Execute(const char* sql) const {
        Check(sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
    }

    void MigrateCache();
    void SplitCache();

    void OpenSplit(Storage storage) {
        Database catalog;
        catalog.Open();
        Check(sqlite3_open16(SplitFile(storage).c_str(), &db));
        Check(sqlite3_busy_timeout(db, 1000));
    }

    void Open(CatalogLanguage language = CatalogLanguage::Russian) {
        const auto folder = CacheFolder();
        if (!CreateDirectoryW(folder.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            throw std::wstring(Tr(L"Не удалось создать папку кэша.", L"Could not create the cache folder."));
        Check(sqlite3_open16(CacheFile(folder, language).c_str(), &db));
        Check(sqlite3_busy_timeout(db, 1000));
        MigrateCache();
        if (language == CatalogLanguage::Russian) SplitCache();
    }
};

struct Statement {
    sqlite3_stmt* stmt = nullptr;

    Statement(const Database& db, const char* sql) {
        Check(sqlite3_prepare_v2(db.db, sql, -1, &stmt, nullptr));
    }
    ~Statement() { sqlite3_finalize(stmt); }

    void Bind(int col, int value) { Check(sqlite3_bind_int(stmt, col, value)); }
    void Bind(int col, double value) { Check(sqlite3_bind_double(stmt, col, value)); }
    void Bind(int col, const std::wstring& value) {
        Check(sqlite3_bind_text16(stmt, col, value.c_str(), static_cast<int>(value.size() * sizeof(wchar_t)),
                                  SQLITE_TRANSIENT));
    }
    std::wstring Text(int col) const {
        const auto value = static_cast<const wchar_t*>(sqlite3_column_text16(stmt, col));
        if (!value) return {};
        return std::wstring(value, sqlite3_column_bytes16(stmt, col) / sizeof(wchar_t));
    }
    bool Next() {
        const int result = sqlite3_step(stmt);
        if (result == SQLITE_ROW) return true;
        if (result != SQLITE_DONE) Check(result);
        return false;
    }
    void Write() {
        if (Next()) Check(SQLITE_ERROR);
        Check(sqlite3_reset(stmt));
    }
};

void Database::MigrateCache() {
    const auto version = [&] {
        Statement row(*this, "PRAGMA user_version");
        return row.Next() ? sqlite3_column_int(row.stmt, 0) : 0;
    };
    if (version() >= 4) return;
    Execute("BEGIN IMMEDIATE");
    if (version() < 1) {
        Execute("PRAGMA encoding='UTF-8';"
                "CREATE TABLE IF NOT EXISTS categories(id INTEGER PRIMARY KEY, position INTEGER NOT NULL,"
                " name TEXT, icon TEXT, description TEXT, banner TEXT);"
                "CREATE TABLE IF NOT EXISTS sections(id INTEGER PRIMARY KEY);"
                "CREATE TABLE IF NOT EXISTS apps(id INTEGER PRIMARY KEY, title TEXT, author TEXT,"
                " version TEXT, platforms TEXT, description TEXT, requirements TEXT,"
                " icon TEXT, slogan TEXT, demo INTEGER, price REAL);"
                "CREATE TABLE IF NOT EXISTS section_apps(section_id INTEGER, position INTEGER,"
                " app_id INTEGER, PRIMARY KEY(section_id, position)) WITHOUT ROWID;"
                "CREATE TABLE IF NOT EXISTS home_sections(position INTEGER PRIMARY KEY, kind INTEGER, category INTEGER);"
                "CREATE TABLE IF NOT EXISTS home_apps(section INTEGER, position INTEGER, app_id INTEGER,"
                " PRIMARY KEY(section, position)) WITHOUT ROWID;"
                "CREATE INDEX IF NOT EXISTS home_apps_by_app ON home_apps(app_id);"
                "CREATE INDEX IF NOT EXISTS section_apps_by_app ON section_apps(app_id);"
                "CREATE TABLE IF NOT EXISTS icons(id INTEGER PRIMARY KEY, url TEXT UNIQUE, data BLOB);");
        Execute("CREATE TABLE cache_policy(kind INTEGER PRIMARY KEY, days INTEGER NOT NULL);"
                "INSERT INTO cache_policy VALUES (0,-1), (1,-1), (2,-1);"
                "CREATE TABLE cache_list_age(scope INTEGER, id INTEGER, saved_at INTEGER NOT NULL,"
                " PRIMARY KEY(scope,id)) WITHOUT ROWID;"
                "INSERT INTO cache_list_age VALUES(0,0,unixepoch()),(1,0,unixepoch());"
                "INSERT INTO cache_list_age SELECT 2,id,unixepoch() FROM sections;"
                "CREATE TABLE cache_media(kind INTEGER, url TEXT, data BLOB NOT NULL, saved_at INTEGER NOT NULL,"
                " PRIMARY KEY(kind,url)) WITHOUT ROWID;"
                "INSERT INTO cache_media SELECT 1,i.url,i.data,unixepoch() FROM icons i"
                " WHERE i.data IS NOT NULL AND i.url IN (SELECT icon FROM apps UNION SELECT icon FROM categories);"
                "INSERT INTO cache_media SELECT 2,i.url,i.data,unixepoch() FROM icons i"
                " WHERE i.data IS NOT NULL AND i.url NOT IN (SELECT url FROM cache_media WHERE kind=1);"
                "DROP TABLE icons;"
                "PRAGMA user_version=1;");
    }
    if (version() < 2) {
        Execute("ALTER TABLE apps ADD COLUMN platform_codes TEXT NOT NULL DEFAULT '';"
                "CREATE TABLE platforms(position INTEGER PRIMARY KEY, code TEXT NOT NULL UNIQUE, name TEXT NOT NULL);"
                "PRAGMA user_version=2;");
    }
    if (version() < 3) {
        Execute("CREATE TABLE app_publishers(app_id INTEGER PRIMARY KEY, name TEXT NOT NULL, user_id INTEGER NOT NULL);"
                "PRAGMA user_version=3;");
    }
    if (version() < 4) {
        Execute("INSERT INTO cache_policy VALUES (3,1), (4,7), (5,1);"
                "CREATE TABLE cache_snapshots(kind INTEGER, language INTEGER, scope TEXT, data BLOB NOT NULL,"
                " saved_at INTEGER NOT NULL, PRIMARY KEY(kind,language,scope)) WITHOUT ROWID;"
                "PRAGMA user_version=4;");
    }
    Execute("COMMIT");
}

void Database::SplitCache() {
    const auto version = [&] {
        Statement row(*this, "PRAGMA user_version");
        return row.Next() ? sqlite3_column_int(row.stmt, 0) : 0;
    };
    if (version() >= 5) return;
    const auto attach = [&](const char* sql, Storage storage) {
        Statement query(*this, sql);
        query.Bind(1, SplitFile(storage));
        query.Write();
    };
    attach("ATTACH DATABASE ? AS media", Storage::Media);
    attach("ATTACH DATABASE ? AS directory", Storage::Directory);
    attach("ATTACH DATABASE ? AS downloads", Storage::Downloads);
    Execute("BEGIN IMMEDIATE");
    if (version() < 5) {
        Execute("CREATE TABLE IF NOT EXISTS media.cache_media(kind INTEGER, url TEXT, data BLOB NOT NULL,"
                " saved_at INTEGER NOT NULL, PRIMARY KEY(kind,url)) WITHOUT ROWID;"
                "CREATE TABLE IF NOT EXISTS directory.cache_snapshots(kind INTEGER, language INTEGER, scope TEXT,"
                " data BLOB NOT NULL, saved_at INTEGER NOT NULL, PRIMARY KEY(kind,language,scope)) WITHOUT ROWID;"
                "CREATE TABLE IF NOT EXISTS downloads.download_history(id INTEGER PRIMARY KEY AUTOINCREMENT,"
                " build INTEGER NOT NULL, version TEXT, url TEXT, title TEXT, folder TEXT,"
                " file TEXT, error TEXT, icon TEXT, date TEXT, state INTEGER NOT NULL,"
                " distribution_type INTEGER NOT NULL DEFAULT 0, archive_path TEXT);");
        bool hasHistory = false, hasManifest = false;
        {
            Statement columns(*this, "PRAGMA main.table_info(download_history)");
            while (columns.Next()) {
                hasHistory = true;
                if (columns.Text(1) == L"distribution_type") hasManifest = true;
            }
        }
        if (hasHistory) {
            if (hasManifest)
                Execute("INSERT INTO downloads.download_history SELECT * FROM main.download_history;");
            else
                Execute("INSERT INTO downloads.download_history SELECT *,0,NULL FROM main.download_history;");
            Execute("INSERT INTO downloads.sqlite_sequence(name,seq)"
                    " SELECT name,seq FROM main.sqlite_sequence WHERE name='download_history'"
                    " AND NOT EXISTS (SELECT 1 FROM downloads.sqlite_sequence WHERE name='download_history');"
                    "UPDATE downloads.sqlite_sequence SET seq=max(seq,coalesce("
                    " (SELECT seq FROM main.sqlite_sequence WHERE name='download_history'),seq))"
                    " WHERE name='download_history'; DROP TABLE main.download_history;");
        }
        Execute("INSERT INTO media.cache_media SELECT * FROM main.cache_media;"
                "INSERT INTO directory.cache_snapshots SELECT * FROM main.cache_snapshots WHERE kind IN (4,5);"
                "DROP TABLE main.cache_media; DELETE FROM main.cache_snapshots WHERE kind IN (4,5);"
                "PRAGMA main.user_version=5;");
    }
    Execute("COMMIT");
    Execute("DETACH DATABASE downloads; DETACH DATABASE directory; DETACH DATABASE media;");
}

enum class ListScope { Home, Categories, Apps, Platforms };

void MarkListSaved(const Database& db, ListScope scope, int id = 0) {
    Statement row(db, "INSERT OR REPLACE INTO cache_list_age VALUES(?,?,unixepoch())");
    row.Bind(1, static_cast<int>(scope));
    row.Bind(2, id);
    row.Write();
}

int CatalogCacheDays(const Database& db, CatalogLanguage language) {
    if (language != CatalogLanguage::Russian) return static_cast<int>(ReadCacheSettings().catalog);
    Statement row(db, "SELECT days FROM cache_policy WHERE kind=0");
    return row.Next() ? sqlite3_column_int(row.stmt, 0) : -1;
}

bool HasFreshList(const Database& db, CatalogLanguage language, ListScope scope, int id = 0) {
    const int days = CatalogCacheDays(db, language);
    Statement row(db, "SELECT 1 FROM cache_list_age WHERE scope=? AND id=?"
                      " AND (?<=0 OR saved_at>unixepoch()-?*86400)");
    row.Bind(1, static_cast<int>(scope));
    row.Bind(2, id);
    row.Bind(3, days);
    row.Bind(4, days);
    return row.Next();
}

void OpenDownloadHistory(Database& db) {
    db.OpenSplit(Storage::Downloads);
}

App ReadAppRow(const Statement& rows) {
    App app;
    app.id = sqlite3_column_int(rows.stmt, 0);
    app.title = rows.Text(1);
    app.author = rows.Text(2);
    app.version = rows.Text(3);
    app.platforms = rows.Text(4);
    app.description = rows.Text(5);
    app.requirements = rows.Text(6);
    app.icon = rows.Text(7);
    app.slogan = rows.Text(8);
    app.demo = sqlite3_column_int(rows.stmt, 9) != 0;
    app.price = sqlite3_column_double(rows.stmt, 10);
    app.platformCodes = SplitPlatformCodes(rows.Text(11));
    app.publisher = rows.Text(12);
    app.publisherId = sqlite3_column_int(rows.stmt, 13);
    return app;
}

void WriteAppRow(Statement& upsert, Statement& publisher, const App& app) {
    upsert.Bind(1, app.id);
    upsert.Bind(2, app.title);
    upsert.Bind(3, app.author);
    upsert.Bind(4, app.version);
    upsert.Bind(5, app.platforms);
    upsert.Bind(6, app.description);
    upsert.Bind(7, app.requirements);
    upsert.Bind(8, app.icon);
    upsert.Bind(9, app.slogan);
    upsert.Bind(10, static_cast<int>(app.demo));
    upsert.Bind(11, app.price);
    upsert.Bind(12, JoinPlatformCodes(app.platformCodes));
    upsert.Write();
    publisher.Bind(1, app.id);
    publisher.Bind(2, app.publisher);
    publisher.Bind(3, app.publisherId);
    publisher.Write();
}

void RemoveUnreferencedApps(const Database& db) {
    db.Execute("DELETE FROM apps WHERE NOT EXISTS (SELECT 1 FROM section_apps WHERE app_id=apps.id)"
               " AND NOT EXISTS (SELECT 1 FROM home_apps WHERE app_id=apps.id);"
               "DELETE FROM app_publishers WHERE NOT EXISTS (SELECT 1 FROM apps WHERE id=app_publishers.app_id);");
}

void PruneCacheRows(const Database& db, bool endSession, int catalogDays) {
    Statement lists(db, "DELETE FROM cache_list_age WHERE (? AND ?=0) OR"
                        " (?>0 AND saved_at<=unixepoch()-?*86400)");
    lists.Bind(1, endSession ? 1 : 0);
    for (int parameter = 2; parameter <= 4; ++parameter) lists.Bind(parameter, catalogDays);
    lists.Write();
    db.Execute("DELETE FROM home_apps WHERE NOT EXISTS (SELECT 1 FROM cache_list_age WHERE scope=0);"
               "DELETE FROM home_sections WHERE NOT EXISTS (SELECT 1 FROM cache_list_age WHERE scope=0);"
               "DELETE FROM categories WHERE NOT EXISTS (SELECT 1 FROM cache_list_age WHERE scope=1);"
               "DELETE FROM platforms WHERE NOT EXISTS (SELECT 1 FROM cache_list_age WHERE scope=3);"
               "DELETE FROM section_apps WHERE NOT EXISTS"
               " (SELECT 1 FROM cache_list_age WHERE scope=2 AND id=section_apps.section_id);"
               "DELETE FROM sections WHERE NOT EXISTS (SELECT 1 FROM cache_list_age WHERE scope=2 AND id=sections.id);");
    RemoveUnreferencedApps(db);
    Statement snapshots(db, "DELETE FROM cache_snapshots WHERE EXISTS (SELECT 1 FROM cache_policy p"
                            " WHERE p.kind=cache_snapshots.kind AND ((? AND p.days=0) OR"
                            " (p.days>0 AND saved_at<=unixepoch()-p.days*86400)))");
    snapshots.Bind(1, endSession ? 1 : 0);
    snapshots.Write();
}

}

CacheSettings ReadCacheSettings() {
    Database db;
    db.Open();
    Statement rows(db, "SELECT days FROM cache_policy ORDER BY kind");
    CacheSettings settings;
    for (auto field : {&settings.catalog, &settings.icons, &settings.screenshots,
                       &settings.distributions, &settings.collections, &settings.users}) {
        if (rows.Next()) *field = static_cast<CacheLifetime>(sqlite3_column_int(rows.stmt, 0));
    }
    return settings;
}

void SaveCacheSettings(const CacheSettings& settings) {
    Database db;
    db.Open();
    db.Execute("BEGIN IMMEDIATE");
    Statement row(db, "UPDATE cache_policy SET days=? WHERE kind=?");
    int kind = 0;
    for (const auto lifetime : {settings.catalog, settings.icons, settings.screenshots,
                                settings.distributions, settings.collections, settings.users}) {
        row.Bind(1, static_cast<int>(lifetime));
        row.Bind(2, kind++);
        row.Write();
    }
    db.Execute("COMMIT");
    PruneCache(false);
}

namespace {

int CacheDays(const CacheSettings& settings, CacheKind kind) {
    switch (kind) {
    case CacheKind::Icons: return static_cast<int>(settings.icons);
    case CacheKind::Screenshots: return static_cast<int>(settings.screenshots);
    case CacheKind::Distributions: return static_cast<int>(settings.distributions);
    case CacheKind::Collections: return static_cast<int>(settings.collections);
    case CacheKind::Users: return static_cast<int>(settings.users);
    default: return static_cast<int>(settings.catalog);
    }
}

void PruneSplitRows(const Database& db, Storage storage, bool endSession, const CacheSettings& settings) {
    if (storage == Storage::Downloads) return;
    const bool media = storage == Storage::Media;
    Statement rows(db, media ?
        "DELETE FROM cache_media WHERE kind=? AND ((? AND ?=0) OR (? > 0 AND saved_at<=unixepoch()-?*86400))" :
        "DELETE FROM cache_snapshots WHERE kind=? AND ((? AND ?=0) OR (? > 0 AND saved_at<=unixepoch()-?*86400))");
    for (const auto kind : {media ? CacheKind::Icons : CacheKind::Collections,
                            media ? CacheKind::Screenshots : CacheKind::Users}) {
        rows.Bind(1, static_cast<int>(kind));
        rows.Bind(2, endSession ? 1 : 0);
        const int days = CacheDays(settings, kind);
        for (int parameter = 3; parameter <= 5; ++parameter) rows.Bind(parameter, days);
        rows.Write();
    }
}

void VacuumCache(const Database& db) {
    const auto result = sqlite3_exec(db.db, "VACUUM", nullptr, nullptr, nullptr);
    if (result != SQLITE_OK)
        throw std::wstring(result == SQLITE_BUSY || result == SQLITE_LOCKED ?
            Tr(L"База занята. Повторите оптимизацию позже.", L"The database is busy. Try optimizing it again later.") :
            Tr(L"Не удалось оптимизировать базу данных.", L"Could not optimize the database."));
}

}

void PruneCache(bool endSession) {
    const auto folder = CacheFolder();
    const auto settings = ReadCacheSettings();
    for (const auto& locale : CatalogLocales()) {
        if (GetFileAttributesW(CacheFile(folder, locale.language).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        Database db;
        db.Open(locale.language);
        db.Execute("BEGIN IMMEDIATE");
        PruneCacheRows(db, endSession, static_cast<int>(settings.catalog));
        db.Execute("COMMIT");
    }
    for (const auto storage : {Storage::Media, Storage::Directory}) {
        Database db;
        db.OpenSplit(storage);
        db.Execute("BEGIN IMMEDIATE");
        PruneSplitRows(db, storage, endSession, settings);
        db.Execute("COMMIT");
    }
}

void OptimizeCache(HANDLE stop, const std::function<void(const std::wstring&)>& report) {
    const auto folder = CacheFolder();
    const auto settings = ReadCacheSettings();
    const auto optimize = [&](Database& db, const std::wstring& name, const std::function<void()>& clean) {
        Check(sqlite3_busy_timeout(db.db, 4000));
        sqlite3_progress_handler(db.db, 1000, [](void* context) -> int {
            return WaitForSingleObject(static_cast<HANDLE>(context), 0) == WAIT_OBJECT_0;
        }, stop);
        if (clean) {
            report(name + Tr(L" — очистка", L" — cleaning"));
            db.Execute("BEGIN IMMEDIATE");
            clean();
            db.Execute("COMMIT");
        }
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
        report(name + Tr(L" — уплотнение", L" — compacting"));
        VacuumCache(db);
    };
    for (const auto& locale : CatalogLocales()) {
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
        if (GetFileAttributesW(CacheFile(folder, locale.language).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        Database db;
        db.Open(locale.language);
        optimize(db, std::wstring(Tr(L"Каталог", L"Catalog")) + L" (" + locale.code + L")", [&] {
            PruneCacheRows(db, false, static_cast<int>(settings.catalog));
        });
    }
    for (const auto storage : {Storage::Media, Storage::Directory, Storage::Downloads}) {
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
        Database db;
        db.OpenSplit(storage);
        const auto name = storage == Storage::Media ? Tr(L"Медиа", L"Media") :
            storage == Storage::Directory ? Tr(L"Коллекции и пользователи", L"Collections and users") :
                                            Tr(L"История загрузок", L"Download history");
        if (storage == Storage::Downloads) optimize(db, name, {});
        else optimize(db, name, [&] { PruneSplitRows(db, storage, false, settings); });
    }
}

std::vector<DownloadRecord> ReadDownloadHistory() {
    Database db;
    OpenDownloadHistory(db);
    Statement rows(db, "SELECT id, build, version, url, title, folder, file, error, icon, date, state, distribution_type, archive_path"
                       " FROM download_history ORDER BY id");
    std::vector<DownloadRecord> history;
    while (rows.Next()) {
        DownloadRecord record;
        record.historyId = sqlite3_column_int64(rows.stmt, 0);
        record.build.id = sqlite3_column_int(rows.stmt, 1);
        record.build.version = rows.Text(2);
        record.build.url = rows.Text(3);
        record.name = rows.Text(4);
        record.folder = rows.Text(5);
        record.file = rows.Text(6);
        record.error = rows.Text(7);
        record.iconUrl = rows.Text(8);
        record.date = rows.Text(9);
        record.state = static_cast<DownloadRecord::State>(sqlite3_column_int(rows.stmt, 10));
        const int type = sqlite3_column_int(rows.stmt, 11);
        if (type == static_cast<int>(DistributionType::Program) ||
            type == static_cast<int>(DistributionType::Installer))
            record.build.type = static_cast<DistributionType>(type);
        record.build.archivePath = rows.Text(12);
        if (record.state == DownloadRecord::State::Active) {
            record.state = DownloadRecord::State::Failed;
            record.error = Tr(L"Скачивание было прервано.", L"The download was interrupted.");
        }
        history.push_back(std::move(record));
    }
    return history;
}

void SaveDownloadHistory(DownloadRecord& record) {
    Database db;
    OpenDownloadHistory(db);
    const bool insert = record.historyId == 0;
    Statement row(db, insert ?
        "INSERT INTO download_history(build, version, url, title, folder, file, error, icon, date, state, distribution_type, archive_path)"
        " VALUES(?,?,?,?,?,?,?,?,?,?,?,?)" :
        "UPDATE download_history SET build=?, version=?, url=?, title=?, folder=?, file=?, error=?,"
        " icon=?, date=?, state=?, distribution_type=?, archive_path=? WHERE id=?");
    row.Bind(1, record.build.id);
    row.Bind(2, record.build.version);
    row.Bind(3, record.build.url);
    row.Bind(4, record.name);
    row.Bind(5, record.folder);
    row.Bind(6, record.file);
    row.Bind(7, record.error);
    row.Bind(8, record.iconUrl);
    row.Bind(9, record.date);
    row.Bind(10, static_cast<int>(record.state));
    row.Bind(11, static_cast<int>(record.build.type));
    row.Bind(12, record.build.archivePath);
    if (!insert) Check(sqlite3_bind_int64(row.stmt, 13, record.historyId));
    row.Write();
    if (insert) record.historyId = sqlite3_last_insert_rowid(db.db);
}

void DeleteDownloadHistory(const std::vector<LONGLONG>& ids) {
    if (ids.empty()) return;
    Database db;
    OpenDownloadHistory(db);
    db.Execute("BEGIN IMMEDIATE");
    Statement row(db, "DELETE FROM download_history WHERE id=?");
    for (auto id : ids) {
        Check(sqlite3_bind_int64(row.stmt, 1, id));
        row.Write();
    }
    db.Execute("COMMIT");
}

std::vector<HomeSection> ReadCachedHome(CatalogLanguage language) {
    Database db;
    db.Open(language);
    db.Execute("BEGIN");
    if (!HasFreshList(db, language, ListScope::Home)) return {};
    Statement sections(db, "SELECT position, kind, category FROM home_sections ORDER BY position");
    std::vector<HomeSection> home;
    while (sections.Next()) {
        const int position = sqlite3_column_int(sections.stmt, 0);
        const auto kind = static_cast<HomeSection::Kind>(sqlite3_column_int(sections.stmt, 1));
        const int category = sqlite3_column_int(sections.stmt, 2);
        HomeSection section = {kind, category, {}};
        Statement apps(db, "SELECT a.*, p.name, p.user_id FROM home_apps h JOIN apps a ON a.id=h.app_id"
                           " LEFT JOIN app_publishers p ON p.app_id=a.id"
                           " WHERE h.section=? ORDER BY h.position");
        apps.Bind(1, position);
        while (apps.Next()) section.apps.push_back(ReadAppRow(apps));
        home.push_back(std::move(section));
    }
    return home;
}

void SaveCachedHome(CatalogLanguage language, const std::vector<HomeSection>& sections, HANDLE stop) {
    Database db;
    db.Open(language);
    db.Execute("BEGIN IMMEDIATE");
    db.Execute("DELETE FROM home_apps; DELETE FROM home_sections;");
    Statement section(db, "INSERT INTO home_sections VALUES(?,?,?)");
    Statement appRow(db, "INSERT OR REPLACE INTO apps VALUES(?,?,?,?,?,?,?,?,?,?,?,?)");
    Statement publisher(db, "INSERT OR REPLACE INTO app_publishers VALUES(?,?,?)");
    Statement member(db, "INSERT INTO home_apps VALUES(?,?,?)");
    for (size_t i = 0; i < sections.size(); ++i) {
        const auto& item = sections[i];
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
        section.Bind(1, static_cast<int>(i));
        section.Bind(2, static_cast<int>(item.kind));
        section.Bind(3, item.category);
        section.Write();
        int position = 0;
        for (const auto& app : item.apps) {
            WriteAppRow(appRow, publisher, app);
            member.Bind(1, static_cast<int>(i));
            member.Bind(2, position++);
            member.Bind(3, app.id);
            member.Write();
        }
    }
    RemoveUnreferencedApps(db);
    if (WaitForSingleObject(stop, 0) != WAIT_OBJECT_0) {
        MarkListSaved(db, ListScope::Home);
        db.Execute("COMMIT");
    }
}

std::vector<Platform> ReadCachedPlatforms(CatalogLanguage language) {
    Database db;
    db.Open(language);
    db.Execute("BEGIN");
    if (!HasFreshList(db, language, ListScope::Platforms)) return {};
    Statement rows(db, "SELECT code,name FROM platforms ORDER BY position");
    std::vector<Platform> platforms;
    while (rows.Next()) platforms.push_back({rows.Text(0), rows.Text(1)});
    return platforms;
}

void SaveCachedPlatforms(CatalogLanguage language, const std::vector<Platform>& platforms, HANDLE stop) {
    Database db;
    db.Open(language);
    db.Execute("BEGIN IMMEDIATE");
    db.Execute("DELETE FROM platforms");
    Statement row(db, "INSERT INTO platforms VALUES(?,?,?)");
    int position = 0;
    for (const auto& platform : platforms) {
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
        row.Bind(1, position++);
        row.Bind(2, platform.code);
        row.Bind(3, platform.name);
        row.Write();
    }
    if (WaitForSingleObject(stop, 0) != WAIT_OBJECT_0) {
        MarkListSaved(db, ListScope::Platforms);
        db.Execute("COMMIT");
    }
}

std::vector<Category> ReadCachedCategories(CatalogLanguage language) {
    Database db;
    db.Open(language);
    db.Execute("BEGIN");
    if (!HasFreshList(db, language, ListScope::Categories)) return {};
    Statement rows(db, "SELECT id, name, icon, description, banner FROM categories ORDER BY position");
    std::vector<Category> categories;
    while (rows.Next()) {
        categories.push_back({sqlite3_column_int(rows.stmt, 0), rows.Text(1), rows.Text(2),
                              rows.Text(3), rows.Text(4)});
    }
    return categories;
}

void SaveCachedCategories(CatalogLanguage language, const std::vector<Category>& categories, HANDLE stop) {
    Database db;
    db.Open(language);
    db.Execute("BEGIN IMMEDIATE");
    db.Execute("DELETE FROM categories");
    Statement add(db, "INSERT INTO categories(id, position, name, icon, description, banner) VALUES(?,?,?,?,?,?)");
    int position = 0;
    for (const auto& category : categories) {
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
        add.Bind(1, category.id);
        add.Bind(2, position++);
        add.Bind(3, category.name);
        add.Bind(4, category.icon);
        add.Bind(5, category.description);
        add.Bind(6, category.banner);
        add.Write();
    }
    if (WaitForSingleObject(stop, 0) != WAIT_OBJECT_0) {
        MarkListSaved(db, ListScope::Categories);
        db.Execute("COMMIT");
    }
}

CachedApps ReadCachedApps(CatalogLanguage language, int category) {
    Database db;
    db.Open(language);
    db.Execute("BEGIN");
    if (!HasFreshList(db, language, ListScope::Apps, category)) return {};
    Statement section(db, "SELECT id FROM sections WHERE id=?");
    section.Bind(1, category);
    CachedApps cached;
    cached.found = section.Next();
    if (!cached.found) return cached;
    Statement rows(db, "SELECT a.*, p.name, p.user_id FROM section_apps s JOIN apps a ON a.id=s.app_id"
                       " LEFT JOIN app_publishers p ON p.app_id=a.id"
                       " WHERE s.section_id=? ORDER BY s.position");
    rows.Bind(1, category);
    while (rows.Next()) {
        // Older lists still display immediately, then refresh once to fill publisher data.
        cached.needsRefresh |= sqlite3_column_type(rows.stmt, 12) == SQLITE_NULL;
        cached.items.push_back(ReadAppRow(rows));
    }
    return cached;
}

void SaveCachedApps(CatalogLanguage language, int category, const std::vector<App>& apps, HANDLE stop) {
    Database db;
    db.Open(language);
    db.Execute("BEGIN IMMEDIATE");
    Statement section(db, "INSERT OR IGNORE INTO sections VALUES(?)");
    section.Bind(1, category);
    section.Write();
    Statement remove(db, "DELETE FROM section_apps WHERE section_id=?");
    remove.Bind(1, category);
    remove.Write();
    Statement upsert(db, "INSERT OR REPLACE INTO apps VALUES(?,?,?,?,?,?,?,?,?,?,?,?)");
    Statement publisher(db, "INSERT OR REPLACE INTO app_publishers VALUES(?,?,?)");
    Statement add(db, "INSERT INTO section_apps VALUES(?,?,?)");
    int position = 0;
    for (const auto& app : apps) {
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
        WriteAppRow(upsert, publisher, app);

        add.Bind(1, category);
        add.Bind(2, position++);
        add.Bind(3, app.id);
        add.Write();
    }
    RemoveUnreferencedApps(db);
    if (WaitForSingleObject(stop, 0) != WAIT_OBJECT_0) {
        MarkListSaved(db, ListScope::Apps, category);
        db.Execute("COMMIT");
    }
}

namespace {

using Json = nlohmann::json;

void BindSnapshotKey(Statement& query, CacheKind kind, CatalogLanguage language, const std::wstring& scope) {
    query.Bind(1, static_cast<int>(kind));
    query.Bind(2, static_cast<int>(language));
    query.Bind(3, scope);
}

template<class T, class Parse>
CachedList<T> ReadSnapshot(const Database& db, CacheKind kind, CatalogLanguage language,
                           const std::wstring& scope, int days, Parse parse) {
    Statement query(db, "SELECT data FROM cache_snapshots WHERE kind=? AND language=? AND scope=?"
                        " AND (?<=0 OR saved_at>unixepoch()-?*86400)");
    BindSnapshotKey(query, kind, language, scope);
    query.Bind(4, days);
    query.Bind(5, days);
    if (!query.Next()) return {};
    const auto bytes = static_cast<const char*>(sqlite3_column_blob(query.stmt, 0));
    const auto size = sqlite3_column_bytes(query.stmt, 0);
    if (!bytes || size <= 0) return {};
    const auto data = Json::parse(bytes, bytes + size);
    if (!data.is_array()) return {};
    CachedList<T> result;
    result.items.reserve(data.size());
    for (const auto& item : data) result.items.push_back(parse(item));
    result.found = true;
    return result;
}

template<class T, class Parse>
CachedList<T> ReadSnapshot(CacheKind kind, CatalogLanguage language, const std::wstring& scope, Parse parse) {
    try {
        Database db;
        if (kind == CacheKind::Distributions) db.Open();
        else db.OpenSplit(Storage::Directory);
        return ReadSnapshot<T>(db, kind, language, scope, CacheDays(ReadCacheSettings(), kind), parse);
    } catch (const std::wstring&) {
    } catch (const Json::exception&) {
    }
    return {};
}

template<class T, class Serialize>
void WriteSnapshot(Statement& query, CacheKind kind, CatalogLanguage language, const std::wstring& scope,
                   const std::vector<T>& items, Serialize serialize, HANDLE stop) {
    auto data = Json::array();
    for (const auto& item : items) {
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
        data.push_back(serialize(item));
    }
    const auto bytes = data.dump();
    if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
    BindSnapshotKey(query, kind, language, scope);
    Check(sqlite3_bind_blob(query.stmt, 4, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT));
    query.Write();
}

template<class T, class Serialize>
void SaveSnapshot(CacheKind kind, CatalogLanguage language, const std::wstring& scope,
                  const std::vector<T>& items, Serialize serialize, HANDLE stop) {
    try {
        Database db;
        if (kind == CacheKind::Distributions) db.Open();
        else db.OpenSplit(Storage::Directory);
        Statement query(db, "INSERT OR REPLACE INTO cache_snapshots VALUES(?,?,?,?,unixepoch())");
        WriteSnapshot(query, kind, language, scope, items, serialize, stop);
    } catch (const std::wstring&) {
    } catch (const Json::exception&) {
    }
}

std::wstring SnapshotText(const Json& item, const char* key) {
    return FromUtf8(item.at(key).get<std::string>());
}

Json DistributionSnapshot(const Distribution& item) {
    Json snapshot = {{"id", item.id}, {"version", ToUtf8(item.version)}, {"platforms", ToUtf8(item.platforms)},
                     {"published", ToUtf8(item.published)}, {"url", ToUtf8(item.url)}, {"notes", ToUtf8(item.notes)},
                     {"notesKnown", item.notesKnown}, {"type", static_cast<int>(item.type)}, {"path", ToUtf8(item.archivePath)}};
    if (item.languageKnown) snapshot["language"] = ToUtf8(item.language);
    return snapshot;
}

Distribution ParseDistributionSnapshot(const Json& item) {
    return {item.at("id").get<int>(), SnapshotText(item, "version"), SnapshotText(item, "platforms"),
            SnapshotText(item, "published"), SnapshotText(item, "url"), SnapshotText(item, "notes"),
            item.at("notesKnown").get<bool>(), static_cast<DistributionType>(item.at("type").get<int>()),
            SnapshotText(item, "path"), FromUtf8(item.value("language", "")), item.contains("language")};
}

Json CollectionSnapshot(const UserCollection& item) {
    auto mosaic = Json::array();
    for (const auto& icon : item.mosaic) mosaic.push_back(ToUtf8(icon));
    return {{"title", ToUtf8(item.title)}, {"description", ToUtf8(item.description)}, {"created", ToUtf8(item.created)},
            {"updated", ToUtf8(item.updated)}, {"count", item.appCount}, {"public", item.isPublic},
            {"system", item.isSystem}, {"id", item.id}, {"owner", item.ownerId}, {"ownerName", ToUtf8(item.ownerName)},
            {"mosaic", std::move(mosaic)}};
}

UserCollection ParseCollectionSnapshot(const Json& item) {
    UserCollection collection{SnapshotText(item, "title"), SnapshotText(item, "description"), SnapshotText(item, "created"),
                             SnapshotText(item, "updated"), item.at("count").get<int>(), item.at("public").get<bool>(),
                             item.at("system").get<bool>(), item.at("id").get<int>(), item.at("owner").get<int>(),
                             {}, SnapshotText(item, "ownerName")};
    for (const auto& icon : item.at("mosaic")) collection.mosaic.push_back(FromUtf8(icon.get<std::string>()));
    return collection;
}

std::wstring CollectionScope(int owner, bool own) {
    return (own ? L"own:" : L"public:") + std::to_wstring(owner);
}

}

CachedList<Distribution> ReadCachedDistributions(CatalogLanguage language, int app) {
    auto cached = ReadSnapshot<Distribution>(CacheKind::Distributions, language, std::to_wstring(app), ParseDistributionSnapshot);
    cached.needsRefresh = std::any_of(cached.items.begin(), cached.items.end(),
                                      [](const Distribution& item) { return !item.languageKnown; });
    return cached;
}

void SaveCachedDistributions(CatalogLanguage language, int app, const std::vector<Distribution>& items, HANDLE stop) {
    SaveSnapshot(CacheKind::Distributions, language, std::to_wstring(app), items, DistributionSnapshot, stop);
}

void UpdateCachedDistributionNotes(CatalogLanguage language, int app, const std::vector<Distribution>& items, HANDLE stop) {
    try {
        Database db;
        const int days = CacheDays(ReadCacheSettings(), CacheKind::Distributions);
        db.Open();
        db.Execute("BEGIN IMMEDIATE");
        const auto scope = std::to_wstring(app);
        auto cached = ReadSnapshot<Distribution>(db, CacheKind::Distributions, language, scope, days, ParseDistributionSnapshot);
        bool changed = false;
        for (auto& build : cached.items) {
            if (build.notesKnown) continue;
            const auto update = std::find_if(items.begin(), items.end(), [&](const Distribution& item) {
                return item.notesKnown && item.id == build.id && item.version == build.version && item.published == build.published;
            });
            if (update == items.end()) continue;
            build.notes = update->notes;
            build.notesKnown = true;
            changed = true;
        }
        if (changed) {
            Statement query(db, "UPDATE cache_snapshots SET data=?4 WHERE kind=?1 AND language=?2 AND scope=?3");
            WriteSnapshot(query, CacheKind::Distributions, language, scope, cached.items, DistributionSnapshot, stop);
        }
        db.Execute("COMMIT");
    } catch (const std::wstring&) {
    } catch (const Json::exception&) {
    }
}

CachedList<UserCollection> ReadCachedCollections(CatalogLanguage language, int owner, bool own) {
    return ReadSnapshot<UserCollection>(CacheKind::Collections, language, CollectionScope(owner, own), ParseCollectionSnapshot);
}

void SaveCachedCollections(CatalogLanguage language, int owner, bool own, const std::vector<UserCollection>& items, HANDLE stop) {
    SaveSnapshot(CacheKind::Collections, language, CollectionScope(owner, own), items, CollectionSnapshot, stop);
}

void InvalidateCachedCollections() {
    try {
        Database db;
        db.OpenSplit(Storage::Directory);
        Statement query(db, "DELETE FROM cache_snapshots WHERE kind=?");
        query.Bind(1, static_cast<int>(CacheKind::Collections));
        query.Write();
    } catch (const std::wstring&) {
    }
}

CachedList<UserSearchResult> ReadCachedUsers(CatalogLanguage language, const std::wstring& query) {
    return ReadSnapshot<UserSearchResult>(CacheKind::Users, language, query, [](const Json& item) {
        return UserSearchResult{item.at("id").get<int>(), SnapshotText(item, "name"),
                                SnapshotText(item, "avatar"), SnapshotText(item, "description")};
    });
}

void SaveCachedUsers(CatalogLanguage language, const std::wstring& query, const std::vector<UserSearchResult>& items, HANDLE stop) {
    SaveSnapshot(CacheKind::Users, language, query, items, [](const UserSearchResult& item) {
        return Json{{"id", item.id}, {"name", ToUtf8(item.name)}, {"avatar", ToUtf8(item.avatar)},
                    {"description", ToUtf8(item.description)}};
    }, stop);
}

void ReadCachedAppIcons(HANDLE stop,
                        const std::function<bool(const std::wstring&, const std::string&)>& visit) {
    Database db;
    db.OpenSplit(Storage::Media);
    Statement rows(db, "SELECT url, data FROM cache_media WHERE kind=1"
                       " AND length(data) BETWEEN 1 AND ?"
                       " AND (?<=0 OR saved_at>unixepoch()-?*86400)");
    rows.Bind(1, static_cast<int>(Store::IconLimit));
    const int days = CacheDays(ReadCacheSettings(), CacheKind::Icons);
    rows.Bind(2, days);
    rows.Bind(3, days);
    while (WaitForSingleObject(stop, 0) != WAIT_OBJECT_0 && rows.Next()) {
        const auto data = static_cast<const char*>(sqlite3_column_blob(rows.stmt, 1));
        const int size = sqlite3_column_bytes(rows.stmt, 1);
        if (data && size > 0 && !visit(rows.Text(0), std::string(data, size))) break;
    }
}

std::string ReadCachedImage(CacheKind kind, const std::wstring& url, DWORD limit) {
    try {
        Database db;
        db.OpenSplit(Storage::Media);
        Statement row(db, "SELECT data FROM cache_media WHERE kind=? AND url=?"
                          " AND (?<=0 OR saved_at>unixepoch()-?*86400)");
        row.Bind(1, static_cast<int>(kind));
        row.Bind(2, url);
        const int days = CacheDays(ReadCacheSettings(), kind);
        row.Bind(3, days);
        row.Bind(4, days);
        if (row.Next()) {
            const auto data = static_cast<const char*>(sqlite3_column_blob(row.stmt, 0));
            const int size = sqlite3_column_bytes(row.stmt, 0);
            if (data && size > 0 && static_cast<DWORD>(size) <= limit) return std::string(data, size);
        }
    } catch (const std::wstring&) {
        // A cache error should still allow downloading the icon.
    }
    return {};
}

namespace {

template<class WriteRows>
void SaveImageRows(WriteRows writeRows) {
    try {
        Database db;
        db.OpenSplit(Storage::Media);
        db.Execute("BEGIN IMMEDIATE");
        Statement row(db, "INSERT OR REPLACE INTO cache_media VALUES(?,?,?,unixepoch())");
        writeRows(row);
        db.Execute("COMMIT");
    } catch (const std::wstring&) {
        // Downloaded images can still be displayed.
    }
}

void WriteImageRow(Statement& row, CacheKind kind, const std::wstring& url, const std::string& bytes) {
    row.Bind(1, static_cast<int>(kind));
    row.Bind(2, url);
    Check(sqlite3_bind_blob(row.stmt, 3, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT));
    row.Write();
}

}

void SaveCachedImages(CacheKind kind, const std::vector<std::wstring>& urls,
                      const std::vector<std::string>& images) {
    if (urls.size() != images.size() ||
        std::none_of(images.begin(), images.end(), [](const std::string& image) { return !image.empty(); }))
        return;
    SaveImageRows([&](Statement& row) {
        for (size_t i = 0; i < images.size(); ++i) {
            if (!images[i].empty()) WriteImageRow(row, kind, urls[i], images[i]);
        }
    });
}

void SaveCachedImage(CacheKind kind, const std::wstring& url, const std::string& bytes) {
    if (!bytes.empty()) SaveImageRows([&](Statement& row) { WriteImageRow(row, kind, url, bytes); });
}

}
