#pragma once

#include <vector>

namespace luna {

enum class CatalogLanguage { Russian, English, Ukrainian, Belarusian, Kazakh };

struct CatalogLocale {
    CatalogLanguage language;
    const wchar_t* code;
    const wchar_t* name;
};

struct LanguagePreferences {
    bool englishInterface = false;
    CatalogLanguage catalog = CatalogLanguage::Russian;
};

const std::vector<CatalogLocale>& CatalogLocales();
const CatalogLocale& Locale(CatalogLanguage language);
LanguagePreferences ReadLanguagePreferences();
bool SaveLanguagePreferences(const LanguagePreferences& settings);
void SetEnglishInterface(bool enabled);
bool EnglishInterface();
const wchar_t* Tr(const wchar_t* russian, const wchar_t* english);

}
