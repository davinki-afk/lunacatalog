#include "catalog_cache.h"
#include "localization.h"
#include "sqlite3.h"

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

struct Database {
    sqlite3* db = nullptr;

    ~Database() { sqlite3_close(db); }

    void Execute(const char* sql) const {
        Check(sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
    }

    void MigrateCache();

    void Open(CatalogLanguage language = CatalogLanguage::Russian) {
        const auto folder = CacheFolder();
        if (!CreateDirectoryW(folder.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            throw std::wstring(Tr(L"Не удалось создать папку кэша.", L"Could not create the cache folder."));
        Check(sqlite3_open16(CacheFile(folder, language).c_str(), &db));
        Check(sqlite3_busy_timeout(db, 1000));
        MigrateCache();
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
    if (version() >= 2) return;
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
    Execute("COMMIT");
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
    db.Open();
    db.Execute("CREATE TABLE IF NOT EXISTS download_history(id INTEGER PRIMARY KEY AUTOINCREMENT,"
               " build INTEGER NOT NULL, version TEXT, url TEXT, title TEXT, folder TEXT,"
               " file TEXT, error TEXT, icon TEXT, date TEXT, state INTEGER NOT NULL);");
    bool hasManifest = false;
    {
        Statement columns(db, "PRAGMA table_info(download_history)");
        while (columns.Next()) {
            if (columns.Text(1) == L"distribution_type") hasManifest = true;
        }
    }
    if (!hasManifest) {
        db.Execute("BEGIN IMMEDIATE");
        Statement columns(db, "PRAGMA table_info(download_history)");
        while (columns.Next()) {
            if (columns.Text(1) == L"distribution_type") hasManifest = true;
        }
        if (!hasManifest)
            db.Execute("ALTER TABLE download_history ADD distribution_type INTEGER NOT NULL DEFAULT 0;"
                       "ALTER TABLE download_history ADD archive_path TEXT;");
        db.Execute("COMMIT");
    }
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
    return app;
}

void WriteAppRow(Statement& upsert, const App& app) {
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
}

void RemoveUnreferencedApps(const Database& db) {
    db.Execute("DELETE FROM apps WHERE NOT EXISTS (SELECT 1 FROM section_apps WHERE app_id=apps.id)"
               " AND NOT EXISTS (SELECT 1 FROM home_apps WHERE app_id=apps.id)");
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
    Statement images(db, "DELETE FROM cache_media WHERE EXISTS (SELECT 1 FROM cache_policy p"
                         " WHERE p.kind=cache_media.kind AND ((? AND p.days=0) OR"
                         " (p.days>0 AND saved_at<=unixepoch()-p.days*86400)))");
    images.Bind(1, endSession ? 1 : 0);
    images.Write();
}

}

CacheSettings ReadCacheSettings() {
    Database db;
    db.Open();
    Statement rows(db, "SELECT days FROM cache_policy ORDER BY kind");
    CacheSettings settings;
    for (auto field : {&settings.catalog, &settings.icons, &settings.screenshots}) {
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
    for (const auto lifetime : {settings.catalog, settings.icons, settings.screenshots}) {
        row.Bind(1, static_cast<int>(lifetime));
        row.Bind(2, kind++);
        row.Write();
    }
    PruneCacheRows(db, false, static_cast<int>(settings.catalog));
    db.Execute("COMMIT");
}

void PruneCache(bool endSession) {
    const auto folder = CacheFolder();
    const int days = static_cast<int>(ReadCacheSettings().catalog);
    for (const auto& locale : CatalogLocales()) {
        if (GetFileAttributesW(CacheFile(folder, locale.language).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        Database db;
        db.Open(locale.language);
        db.Execute("BEGIN IMMEDIATE");
        PruneCacheRows(db, endSession, days);
        db.Execute("COMMIT");
    }
}

void OptimizeCache(HANDLE stop) {
    const auto folder = CacheFolder();
    const int days = static_cast<int>(ReadCacheSettings().catalog);
    for (const auto& locale : CatalogLocales()) {
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
        if (GetFileAttributesW(CacheFile(folder, locale.language).c_str()) == INVALID_FILE_ATTRIBUTES) continue;

        Database db;
        db.Open(locale.language);
        Check(sqlite3_busy_timeout(db.db, 4000));
        sqlite3_progress_handler(db.db, 1000, [](void* context) -> int {
            return WaitForSingleObject(static_cast<HANDLE>(context), 0) == WAIT_OBJECT_0;
        }, stop);
        db.Execute("BEGIN IMMEDIATE");
        PruneCacheRows(db, false, days);
        db.Execute("COMMIT");
        const auto result = sqlite3_exec(db.db, "VACUUM", nullptr, nullptr, nullptr);
        if (result != SQLITE_OK)
            throw std::wstring(result == SQLITE_BUSY || result == SQLITE_LOCKED ?
                Tr(L"База занята. Повторите оптимизацию позже.", L"The database is busy. Try optimizing it again later.") : Tr(L"Не удалось оптимизировать базу данных.", L"Could not optimize the database."));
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
        Statement apps(db, "SELECT a.* FROM home_apps h JOIN apps a ON a.id=h.app_id"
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
            WriteAppRow(appRow, app);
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
    Statement rows(db, "SELECT a.* FROM section_apps s JOIN apps a ON a.id=s.app_id"
                       " WHERE s.section_id=? ORDER BY s.position");
    rows.Bind(1, category);
    while (rows.Next()) cached.items.push_back(ReadAppRow(rows));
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
    Statement add(db, "INSERT INTO section_apps VALUES(?,?,?)");
    int position = 0;
    for (const auto& app : apps) {
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
        WriteAppRow(upsert, app);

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

void ReadCachedAppIcons(HANDLE stop,
                        const std::function<bool(const std::wstring&, const std::string&)>& visit) {
    Database db;
    db.Open();
    Statement rows(db, "SELECT media.url, media.data FROM cache_media media"
                       " JOIN cache_policy p ON p.kind=media.kind WHERE media.kind=1"
                       " AND length(media.data) BETWEEN 1 AND ?"
                       " AND (p.days<=0 OR media.saved_at>unixepoch()-p.days*86400)");
    rows.Bind(1, static_cast<int>(Store::IconLimit));
    while (WaitForSingleObject(stop, 0) != WAIT_OBJECT_0 && rows.Next()) {
        const auto data = static_cast<const char*>(sqlite3_column_blob(rows.stmt, 1));
        const int size = sqlite3_column_bytes(rows.stmt, 1);
        if (data && size > 0 && !visit(rows.Text(0), std::string(data, size))) break;
    }
}

std::string ReadCachedImage(CacheKind kind, const std::wstring& url, DWORD limit) {
    try {
        Database db;
        db.Open();
        Statement row(db, "SELECT m.data FROM cache_media m JOIN cache_policy p ON p.kind=m.kind"
                          " WHERE m.kind=? AND m.url=? AND (p.days<=0 OR m.saved_at>unixepoch()-p.days*86400)");
        row.Bind(1, static_cast<int>(kind));
        row.Bind(2, url);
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
        db.Open();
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
