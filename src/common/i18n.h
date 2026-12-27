#pragma once

#include <string>

struct Config;

// Resolved UI language ids.  The persisted tag is stored in Config::language.
enum UiLanguage {
    LANG_ZH_CN = 0,
    LANG_ZH_TW = 1,
    LANG_EN    = 2,
    LANG_JA    = 3,
    LANG_RU    = 4,
    LANG_DE    = 5,
    LANG_FR    = 6,
    LANG_COUNT = 7
};

// 0 = auto, 1..7 = explicit language (same order as the settings language list).
int LanguageSelection(const std::wstring& tag);
int ResolveLanguage(const std::wstring& tag);
int LanguageOf(const Config& c);
const wchar_t* LanguageTag(int selection);
const wchar_t* LanguageLocale(int lang);
const wchar_t* LanguageNativeName(int selection);

// Localized UI text.  zh is the simplified-Chinese source, en is the English source and
// also the dictionary key for Japanese / Russian / German / French.  Unknown strings
// fall back to English, never to an empty label.
std::wstring I18nText(int lang, const wchar_t* zh, const wchar_t* en);
std::wstring I18n(const Config& c, const wchar_t* zh, const wchar_t* en);
