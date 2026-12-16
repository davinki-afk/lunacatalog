#include "localization.h"

#include <windows.h>
#include <algorithm>

namespace luna {
namespace {

bool englishInterface = false;
const wchar_t* const SettingsKey = L"Software\\LunaCatalog";

LanguagePreferences DetectLanguagePreferences() {
    switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
    case LANG_RUSSIAN: return {false, CatalogLanguage::Russian};
    case LANG_UKRAINIAN: return {true, CatalogLanguage::Ukrainian};
    case LANG_BELARUSIAN: return {true, CatalogLanguage::Belarusian};
    case LANG_KAZAK: return {true, CatalogLanguage::Kazakh};
    default: return {true, CatalogLanguage::English};
    }
}

}

const std::vector<CatalogLocale>& CatalogLocales() {
    // The locales advertised by the LunaStore API. Discovery verifies them against its response headers.
    static const std::vector<CatalogLocale> locales = {
        {CatalogLanguage::Russian, L"ru", L"Русский"},
        {CatalogLanguage::English, L"en", L"English"},
        {CatalogLanguage::Ukrainian, L"uk", L"Українська"},
        {CatalogLanguage::Belarusian, L"be", L"Беларуская"},
        {CatalogLanguage::Kazakh, L"kk", L"Қазақша"}
    };
    return locales;
}

const CatalogLocale& Locale(CatalogLanguage language) {
    const auto& locales = CatalogLocales();
    const auto match = std::find_if(locales.begin(), locales.end(),
        [language](const CatalogLocale& locale) { return locale.language == language; });
    return match == locales.end() ? locales.front() : *match;
}

LanguagePreferences ReadLanguagePreferences() {
    HKEY key = nullptr;
    auto result = RegOpenKeyExW(HKEY_CURRENT_USER, SettingsKey, 0, KEY_QUERY_VALUE, &key);
    if (result == ERROR_SUCCESS) {
        wchar_t value[16] = {};
        DWORD size = sizeof(value) - sizeof(wchar_t), type = 0;
        result = RegQueryValueExW(key, L"Languages", nullptr, &type,
                                  reinterpret_cast<BYTE*>(value), &size);
        RegCloseKey(key);
        if (result == ERROR_SUCCESS && type == REG_SZ && value[2] == L'|') {
            const bool english = value[0] == L'e' && value[1] == L'n';
            const bool russian = value[0] == L'r' && value[1] == L'u';
            for (const auto& locale : CatalogLocales()) {
                if ((english || russian) && lstrcmpiW(value + 3, locale.code) == 0)
                    return {english, locale.language};
            }
        }
    }

    const auto detected = DetectLanguagePreferences();
    if (result == ERROR_FILE_NOT_FOUND || result == ERROR_PATH_NOT_FOUND)
        SaveLanguagePreferences(detected);
    return detected;
}

bool SaveLanguagePreferences(const LanguagePreferences& settings) {
    const wchar_t* code = Locale(settings.catalog).code;
    const wchar_t value[] = {settings.englishInterface ? L'e' : L'r', settings.englishInterface ? L'n' : L'u',
                             L'|', code[0], code[1], L'\0'};
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, SettingsKey, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    const auto result = RegSetValueExW(key, L"Languages", 0, REG_SZ,
                                      reinterpret_cast<const BYTE*>(value), sizeof(value));
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

void SetEnglishInterface(bool enabled) { englishInterface = enabled; }
bool EnglishInterface() { return englishInterface; }
const wchar_t* Tr(const wchar_t* russian, const wchar_t* english) { return EnglishInterface() ? english : russian; }

}
