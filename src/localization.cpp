#include "localization.h"

#include <windows.h>
#include <algorithm>
#include <cwchar>

namespace luna {
namespace {

CatalogLanguage interfaceLanguage = CatalogLanguage::Russian;
const wchar_t* const SettingsKey = L"Software\\LunaCatalog";

LanguagePreferences DetectLanguagePreferences() {
    switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
    case LANG_RUSSIAN: return {CatalogLanguage::Russian, CatalogLanguage::Russian};
    case LANG_UKRAINIAN: return {CatalogLanguage::Ukrainian, CatalogLanguage::Ukrainian};
    case LANG_BELARUSIAN: return {CatalogLanguage::Belarusian, CatalogLanguage::Belarusian};
    case LANG_KAZAK: return {CatalogLanguage::Kazakh, CatalogLanguage::Kazakh};
    default: return {CatalogLanguage::English, CatalogLanguage::English};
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
            const wchar_t interfaceCode[] = {value[0], value[1], L'\0'};
            for (const auto& ui : CatalogLocales()) {
                if (lstrcmpiW(interfaceCode, ui.code) != 0) continue;
                for (const auto& catalog : CatalogLocales()) {
                    if (lstrcmpiW(value + 3, catalog.code) == 0)
                        return {ui.language, catalog.language};
                }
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
    const wchar_t* ui = Locale(settings.ui).code;
    const wchar_t value[] = {ui[0], ui[1],
                             L'|', code[0], code[1], L'\0'};
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, SettingsKey, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    const auto result = RegSetValueExW(key, L"Languages", 0, REG_SZ,
                                      reinterpret_cast<const BYTE*>(value), sizeof(value));
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

void SetInterfaceLanguage(CatalogLanguage language) { interfaceLanguage = language; }
CatalogLanguage InterfaceLanguage() { return interfaceLanguage; }

const wchar_t* Tr(const wchar_t* russian, const wchar_t* english) {
    if (interfaceLanguage == CatalogLanguage::Russian) return russian;
    if (interfaceLanguage == CatalogLanguage::English) return english;
    struct Translation {
        const wchar_t* russian;
        const wchar_t* english;
        const wchar_t* ukrainian;
        const wchar_t* belarusian;
        const wchar_t* kazakh;
    };
    static const Translation translations[] = {
#include "interface_translations.inc"
    };
    const auto less = [](const Translation& left, const Translation& right) {
        const int compare = std::wcscmp(left.russian, right.russian);
        return compare < 0 || (compare == 0 && std::wcscmp(left.english, right.english) < 0);
    };
    const Translation key = {russian, english, nullptr, nullptr, nullptr};
    const auto end = translations + sizeof(translations) / sizeof(translations[0]);
    const auto found = std::lower_bound(translations, end, key, less);
    if (found == end || less(key, *found)) return english;
    switch (interfaceLanguage) {
    case CatalogLanguage::Ukrainian: return found->ukrainian;
    case CatalogLanguage::Belarusian: return found->belarusian;
    case CatalogLanguage::Kazakh: return found->kazakh;
    default: return english;
    }
}

}
