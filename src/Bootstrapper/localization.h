// String tables for both front ends. The tables (shared/localization/*.json) are embedded in the stub as RCDATA,
// selected by language and merged with per-project overrides from the package header ("ui.strings.<lang>").
#pragma once

#include "Common/json.h"

#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace fsetup::boot {

// The built-in table for a BCP-47 tag ("zh-Hant-HK" -> "zh-TW", "de-CH" -> "de-DE"), or empty if the installer does
// not ship that language.
[[nodiscard]] std::wstring BuiltInLanguage(std::wstring_view tag);

// A language the installer offers in its picker: the resolved table tag and the language's own name ("Русский").
struct LanguageChoice {
    std::wstring tag;
    std::wstring name;
};

class Strings {
public:
    // requested: "/lang" value (may be empty). packageDefault: ui.defaultLanguage ("auto" or a tag).
    // languages: ui.languages. When it names at least one known language, defaultLanguage and the Windows display
    // languages only pick from it, falling back to its first entry; "/lang" is a command-line override and still wins.
    // Empty = every built-in language plus every language the package brings strings for, as before.
    void Load(const std::wstring& requested, const std::wstring& packageDefault, const json::Value& overrides,
              const std::vector<std::wstring>& languages = {});

    // Switches to another offered language at run time (the picker). False, and nothing changes, if the tag is not in
    // Offered().
    bool SetLanguage(const std::wstring& tag);

    [[nodiscard]] const std::wstring& Language() const noexcept { return language_; }
    [[nodiscard]] const json::Value& Table() const noexcept { return table_; }
    // The languages of ui.languages that resolved to a table, in the project's order; empty when the list is unset.
    [[nodiscard]] const std::vector<LanguageChoice>& Offered() const noexcept { return offered_; }
    [[nodiscard]] bool IsOffered(const std::wstring& tag) const;
    [[nodiscard]] std::wstring Get(std::string_view key) const;
    [[nodiscard]] std::wstring Fmt(std::string_view key, std::initializer_list<std::wstring_view> args) const;

private:
    [[nodiscard]] std::wstring Resolve(const std::wstring& tag) const;
    void Apply(const std::wstring& lang);

    std::wstring language_ = L"en-US";
    json::Value table_;
    json::Value overrides_;
    std::vector<LanguageChoice> offered_;
};

}  // namespace fsetup::boot
