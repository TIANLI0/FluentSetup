#include "Install.Core/engine.h"

#include "Common/fs.h"
#include "Common/log.h"
#include "Common/parallel.h"
#include "Common/security.h"
#include "Common/text.h"
#include "Common/version.h"
#include "Install.Core/integration.h"
#include "Install.Core/journal.h"
#include "Install.Core/legacy_msi.h"
#include "Install.Core/shortcuts.h"

#include <objbase.h>
#include <shlobj.h>

#include <algorithm>
#include <system_error>
#include <thread>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace fsetup::install {

// ---------------------------------------------------------------------------------------------------------------
// Serialisation helpers

const char* StateName(State s) noexcept {
    switch (s) {
        case State::Idle: return "Idle";
        case State::Validating: return "Validating";
        case State::WaitingForElevation: return "WaitingForElevation";
        case State::Preparing: return "Preparing";
        case State::Extracting: return "Extracting";
        case State::Installing: return "Installing";
        case State::Registering: return "Registering";
        case State::Finalizing: return "Finalizing";
        case State::Removing: return "Removing";
        case State::Completed: return "Completed";
        case State::Cancelling: return "Cancelling";
        case State::RollingBack: return "RollingBack";
        case State::Failed: return "Failed";
        case State::Downloading: return "Downloading";
        case State::InstallingPrerequisites: return "InstallingPrerequisites";
    }
    return "Idle";
}

json::Value ProgressToJson(const Progress& p) {
    json::Value v;
    v.set("state", StateName(p.state));
    v.set("fraction", p.fraction);
    v.set("detail", p.detail);
    v.set("cancellable", p.cancellable);
    return v;
}

Progress ProgressFromJson(const json::Value& v) {
    Progress p;
    const std::string& s = v["state"].asString();
    for (int i = 0; i <= static_cast<int>(State::Failed); ++i) {
        if (s == StateName(static_cast<State>(i))) p.state = static_cast<State>(i);
    }
    p.fraction = std::clamp(v["fraction"].asDouble(-1), -1.0, 1.0);
    p.detail = v["detail"].asWide().substr(0, 1024);
    p.cancellable = v["cancellable"].asBool(true);
    return p;
}

json::Value OptionsToJson(const InstallOptions& o) {
    json::Value v;
    v.set("installDir", o.installDir);
    v.set("scope", ScopeName(o.scope));
    v.set("desktopShortcut", o.desktopShortcut);
    v.set("startMenuShortcut", o.startMenuShortcut);
    json::Value choices = json::Value::MakeObject();
    for (const auto& [id, on] : o.choices) choices.set(id, on);
    v.set("choices", choices);
    v.set("variant", o.variant);
    v.set("variantChosen", o.variantChosen);
    v.set("removeUserData", o.removeUserData);
    json::Value inputs = json::Value::MakeObject();
    for (const auto& [id, value] : o.inputs) inputs.set(id, value);
    v.set("inputs", inputs);
    if (!o.sourcePackage.empty()) v.set("sourcePackage", o.sourcePackage);
    if (!o.updateChannel.empty()) v.set("updateChannel", o.updateChannel);
    if (!o.language.empty()) v.set("language", o.language);
    return v;
}

bool OptionsFromJson(const json::Value& v, InstallOptions& o) {
    if (!v.isObject() || !v["installDir"].isString()) return false;
    const std::string& scope = v["scope"].asString();
    if (scope != "user" && scope != "machine") return false;
    o.installDir = v["installDir"].asWide();
    if (o.installDir.size() > 1024) return false;
    o.scope = scope == "machine" ? Scope::Machine : Scope::User;
    o.desktopShortcut = v["desktopShortcut"].asBool(false);
    o.startMenuShortcut = v["startMenuShortcut"].asBool(true);
    if (v["choices"].object().size() > 16) return false;
    for (const auto& [id, on] : v["choices"].object()) {
        if (id.size() > 32 || !on.isBool()) return false;
        o.choices[id] = on.asBool();
    }
    o.variant = v["variant"].asString();
    o.variantChosen = v["variantChosen"].asBool(false);
    o.removeUserData = v["removeUserData"].asBool(false);
    if (o.variant.size() > 32) return false;
    if (v["inputs"].object().size() > 8) return false;
    for (const auto& [id, value] : v["inputs"].object()) {
        if (id.empty() || id.size() > 32 || !value.isString() || value.asString().size() > 4096) return false;
        o.inputs[id] = value.asWide();
    }
    if (v.has("sourcePackage")) {
        std::wstring source;
        if (path::ValidateAbsoluteSyntax(v["sourcePackage"].asWide(), source) != path::Problem::None) return false;
        o.sourcePackage = source;
    }
    if (v.has("updateChannel")) {
        o.updateChannel = v["updateChannel"].asWide();
        if (!IsUpdateChannelName(o.updateChannel)) return false;
    }
    if (v.has("language")) {
        o.language = v["language"].asWide();
        if (!IsLanguageTagName(o.language)) return false;
    }
    return true;
}

json::Value OutcomeToJson(const Outcome& o) {
    json::Value v;
    v.set("code", static_cast<int64_t>(o.code));
    v.set("detail", o.detail);
    v.set("rolledBack", o.rolledBack);
    v.set("upgrade", o.upgrade);
    v.set("leftovers", o.leftovers);
    v.set("installDir", o.installDir);
    v.set("mainExecutable", o.mainExecutable);
    json::Value d = json::Value::MakeArray();
    for (const auto& p : o.deferredDeletes) d.push(p);
    v.set("deferred", d);
    json::Value w = json::Value::MakeArray();
    for (const auto& s : o.warnings) w.push(s);
    v.set("warnings", w);
    v.set("rebootRequired", o.rebootRequired);
    if (!o.messageKey.empty()) v.set("messageKey", o.messageKey);
    return v;
}

Outcome OutcomeFromJson(const json::Value& v) {
    Outcome o;
    const int64_t code = v["code"].asInt(static_cast<int64_t>(ErrorCode::Internal));
    o.code = (code >= 0 && code <= static_cast<int64_t>(kLastErrorCode)) ? static_cast<ErrorCode>(code) : ErrorCode::Internal;
    o.detail = v["detail"].asWide();
    o.rolledBack = v["rolledBack"].asBool();
    o.upgrade = v["upgrade"].asBool();
    o.leftovers = v["leftovers"].asBool();
    o.installDir = v["installDir"].asWide();
    o.mainExecutable = v["mainExecutable"].asWide();
    for (const auto& d : v["deferred"].array()) o.deferredDeletes.push_back(d.asWide());
    for (const auto& w : v["warnings"].array()) o.warnings.push_back(w.asWide().substr(0, 512));
    o.rebootRequired = v["rebootRequired"].asBool(false);
    // Only the name of a built-in message (from the elevated worker): "error." and letters.
    if (const std::string& key = v["messageKey"].asString();
        key.size() <= 64 && key.rfind("error.", 0) == 0 && std::all_of(key.begin() + 6, key.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); })) {
        o.messageKey = key;
    }
    return o;
}

// ---------------------------------------------------------------------------------------------------------------
// Progress reporting with throttling (never more often than every 40 ms unless the state changes).

class Reporter {
public:
    explicit Reporter(IProgressSink& sink) : sink_(sink) {}

    void Set(State s, double fraction, std::wstring detail = {}, bool cancellable = true) {
        current_.state = s;
        current_.fraction = fraction;
        current_.detail = std::move(detail);
        current_.cancellable = cancellable;
        Emit(true);
        if (s != State::Completed && s != State::Failed) log::Info(L"State -> %S", StateName(s));
    }
    void Update(double fraction, const std::wstring& detail) {
        current_.fraction = fraction;
        current_.detail = detail;
        Emit(false);
    }
    [[nodiscard]] State state() const noexcept { return current_.state; }

private:
    void Emit(bool force) {
        const ULONGLONG now = ::GetTickCount64();
        if (!force && now - last_ < 40) return;
        last_ = now;
        sink_.OnProgress(current_);
    }
    IProgressSink& sink_;
    Progress current_;
    ULONGLONG last_ = 0;
};

namespace {

struct ComScope {
    HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ~ComScope() {
        if (SUCCEEDED(hr)) ::CoUninitialize();
    }
};

void ThrowIfCancelled(const std::atomic<bool>& cancel) {
    if (cancel.load()) throw Failure(ErrorCode::Cancelled, L"Cancelled by the user");
}

std::wstring Describe(const Failure& f) {
    std::wstring s = f.detail();
    if (f.systemError() != 0) s += Printf(L" (system error %lu: %s)", f.systemError(), Win32Message(f.systemError()).c_str());
    return s;
}

void ThrowMove(DWORD e, const std::wstring& what) {
    throw Failure(ClassifyWin32(e), what, e);
}

std::wstring ShortcutName(const Package& pkg) { return path::SanitizeName(pkg.name) + L".lnk"; }

bool HasLegacyMsi(const Extensions& ext) { return !ext.legacyMsiProductCodes.empty() || !ext.legacyMsiUpgradeCodes.empty(); }

// install.legacyMsi: removes the older versions Windows Installer has registered, each through Windows Installer (no UI,
// no restart). Not installed any more counts as removed; a restart Windows Installer asks for makes setup exit with 3010.
// Anything else stops the install, which has not changed anything of its own yet.
void RemoveLegacyMsiProducts(const Extensions& ext, Reporter& rep, Outcome& out) {
    if (!HasLegacyMsi(ext)) return;
    const std::vector<MsiProduct> products = FindMsiProducts(ext.legacyMsiProductCodes, ext.legacyMsiUpgradeCodes);
    if (products.empty()) log::Info(L"No older version installed by Windows Installer (install.legacyMsi)");
    for (const MsiProduct& p : products) {
        const std::wstring what = (p.name.empty() ? p.productCode : p.name) + (p.version.empty() ? std::wstring() : L" " + p.version);
        log::Info(L"Removing %s %s (Windows Installer, %s%s%s)", what.c_str(), p.productCode.c_str(), MsiContextName(p.context),
                  p.installLocation.empty() ? L"" : L", ", p.installLocation.c_str());
        rep.Set(State::Preparing, -1, what, false);
        DWORD code = 0;
        switch (RemoveMsiProduct(p, code)) {
            case MsiOutcome::Removed: log::Info(L"Removed %s", what.c_str()); break;
            case MsiOutcome::NotInstalled: log::Info(L"%s is not installed any more", what.c_str()); break;
            case MsiOutcome::RebootRequired:
                log::Warn(L"Removed %s; Windows Installer needs a restart to finish (%lu)", what.c_str(), code);
                out.rebootRequired = true;
                break;
            case MsiOutcome::Busy:
                out.messageKey = "error.installerBusy";
                throw Failure(ErrorCode::AlreadyRunning, L"Another installation is in progress (Windows Installer error 1618), so the older version " + what +
                                                             L" cannot be removed now. Try again when it has finished.");
            case MsiOutcome::Declined:
                throw Failure(ErrorCode::ElevationRequired, L"Removing the older version " + what + L", installed for all users, needs administrator rights", code);
            case MsiOutcome::Failed:
                throw Failure(ErrorCode::Failed, Printf(L"Windows Installer could not remove the older version %s (error %lu)", what.c_str(), code), code);
        }
    }
}

// Every directory of a set of relative files (and extra directories), deepest first.
std::vector<std::wstring> ImpliedDirectories(const std::vector<std::wstring>& files, const std::vector<std::wstring>& extra) {
    std::unordered_set<std::wstring> seen;
    std::vector<std::wstring> out;
    const auto add = [&](const std::wstring& d) {
        if (seen.insert(ToLower(d)).second) out.push_back(d);
    };
    for (const auto& f : files) {
        for (size_t pos = f.find(L'\\'); pos != std::wstring::npos; pos = f.find(L'\\', pos + 1)) add(f.substr(0, pos));
    }
    for (const auto& d : extra) {
        add(d);
        for (size_t pos = d.find(L'\\'); pos != std::wstring::npos; pos = d.find(L'\\', pos + 1)) add(d.substr(0, pos));
    }
    std::sort(out.begin(), out.end(), [](const std::wstring& a, const std::wstring& b) {
        const auto depth = [](const std::wstring& s) { return std::count(s.begin(), s.end(), L'\\'); };
        return depth(a) > depth(b);
    });
    return out;
}

void RemoveEmptyDirectories(const std::wstring& root, const std::vector<std::wstring>& relDirsDeepestFirst) {
    for (const auto& rel : relDirsDeepestFirst) {
        const std::wstring d = path::Join(root, rel);
        if (fs::IsDirectory(d) && !fs::IsLinkLike(d) && fs::IsDirectoryEmpty(d)) ::RemoveDirectoryW(path::Long(d).c_str());
    }
}

bool IsProtectedLocation(const std::wstring& dir) {
    static const KNOWNFOLDERID* const kExact[] = {
        &FOLDERID_ProgramFiles,   &FOLDERID_ProgramFilesX86,   &FOLDERID_ProgramFilesCommon, &FOLDERID_ProgramData,
        &FOLDERID_UserProfiles,   &FOLDERID_Profile,           &FOLDERID_Desktop,            &FOLDERID_PublicDesktop,
        &FOLDERID_Documents,      &FOLDERID_Downloads,         &FOLDERID_Pictures,           &FOLDERID_Music,
        &FOLDERID_Videos,         &FOLDERID_LocalAppData,      &FOLDERID_RoamingAppData,     &FOLDERID_UserProgramFiles,
        &FOLDERID_Programs,       &FOLDERID_CommonPrograms,    &FOLDERID_Startup,            &FOLDERID_Public,
        &FOLDERID_LocalAppDataLow, &FOLDERID_StartMenu,        &FOLDERID_CommonStartMenu,
    };
    for (const auto* id : kExact) {
        const std::wstring f = path::KnownFolder(*id);
        if (!f.empty() && EqualsIgnoreCase(f, dir)) return true;
    }
    const std::wstring windows = path::KnownFolder(FOLDERID_Windows);
    if (!windows.empty() && path::IsSameOrUnder(dir, windows)) return true;
    // An ancestor of any of the above (e.g. "C:\Users") is just as bad.
    for (const auto* id : kExact) {
        const std::wstring f = path::KnownFolder(*id);
        if (!f.empty() && path::IsStrictlyUnder(f, dir)) return true;
    }
    return false;
}

// A verified file that is about to run: open read-only with writes and deletion denied (so it cannot be changed,
// replaced or moved away by path) and hashed through that handle.
struct LockedFile {
    UniqueHandle lock;
    Sha256Digest digest{};
};

LockedFile LockFile(const std::wstring& file) {
    LockedFile f;
    f.lock.reset(::CreateFileW(path::Long(file).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!f.lock) ThrowWin32(L"Cannot open " + file);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(f.lock.get(), &info) || (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
        info.nNumberOfLinks != 1) {
        throw Failure(ErrorCode::UnsafePath, L"Not a plain file: " + file);
    }
    f.digest = fs::HashFile(f.lock.get());
    return f;
}

// Decodes one file of a file set (the redist set of bundled prerequisite installers) into `dest` (created new),
// verifying the stream and the file hash. Returns that hash.
Sha256Digest ExtractSetFile(const archive::Container& container, const FileSet& set, const std::wstring& rel, const std::wstring& dest) {
    const auto it = std::find_if(set.files.begin(), set.files.end(), [&](const FileInfo& f) { return EqualsIgnoreCase(f.path, rel); });
    if (it == set.files.end()) throw Failure(ErrorCode::PackageCorrupt, L"Bundled file missing: " + rel);
    const StreamInfo& si = set.streams[it->stream];
    archive::StreamReader reader(container, si.offset, si.size, si.rawSize, si.sha256);
    std::vector<uint8_t> buffer(1u << 20);
    for (uint64_t skip = it->offset; skip > 0;) {
        const size_t n = reader.Read(buffer.data(), static_cast<size_t>(std::min<uint64_t>(skip, buffer.size())));
        if (n == 0) throw Failure(ErrorCode::PackageCorrupt, L"Stream ended early before " + rel);
        skip -= n;
    }
    UniqueHandle h(::CreateFileW(path::Long(dest).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h) ThrowWin32(L"Cannot create " + dest);
    Sha256 hash;
    for (uint64_t left = it->size; left > 0;) {
        const size_t n = reader.Read(buffer.data(), static_cast<size_t>(std::min<uint64_t>(left, buffer.size())));
        if (n == 0) throw Failure(ErrorCode::PackageCorrupt, L"Stream ended early in " + rel);
        hash.Update(buffer.data(), n);
        DWORD written = 0;
        if (!::WriteFile(h.get(), buffer.data(), static_cast<DWORD>(n), &written, nullptr) || written != n) ThrowWin32(L"Cannot write " + dest);
        left -= n;
    }
    if (hash.Finish() != it->sha256) throw Failure(ErrorCode::PackageCorrupt, L"Checksum mismatch for " + rel);
    return it->sha256;
}

bool InUse(DWORD e) { return e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_USER_MAPPED_FILE || e == ERROR_ACCESS_DENIED; }

// Covered by an item of the new set: the same item, or inside a tree the new set writes.
bool StillWritten(const RegistryItem& old, const std::vector<RegistryItem>& now) {
    for (const auto& n : now) {
        if (SameRegistryItem(old, n)) return true;
        if (n.tree && (EqualsIgnoreCase(old.key, n.key) || StartsWithIgnoreCase(old.key, n.key + L"\\"))) return true;
        if (old.tree && (EqualsIgnoreCase(n.key, old.key) || StartsWithIgnoreCase(n.key, old.key + L"\\"))) return true;
    }
    return false;
}

bool ProbeWritable(const std::wstring& dir) {
    std::wstring probe = dir;
    while (!probe.empty() && !fs::IsDirectory(probe)) {
        const std::wstring parent = path::Parent(probe);
        if (parent == probe || parent.empty()) return false;
        probe = parent;
    }
    const std::wstring test = path::Join(probe, L"fsetup-probe-" + RandomToken().substr(0, 12));
    if (!::CreateDirectoryW(path::Long(test).c_str(), nullptr)) return ::GetLastError() != ERROR_ACCESS_DENIED;
    ::RemoveDirectoryW(path::Long(test).c_str());
    return true;
}

// ---- bulk file operations -------------------------------------------------------------------------------------
// Installing, replacing and removing thousands of files is bound by per-file latency in the file system and its
// filters (virus scanners), not by CPU or bandwidth. These helpers issue the independent calls from several threads.
// They never touch the journal: callers write every journal entry on their own thread, before the change it covers.

// The distinct parent directories of `rels` (relative paths), grouped by depth, shallowest first.
std::vector<std::vector<std::wstring>> ParentDirsByDepth(const std::vector<const std::wstring*>& rels) {
    std::vector<std::vector<std::wstring>> levels;
    std::unordered_set<std::wstring> seen;
    for (const std::wstring* rel : rels) {
        for (size_t p = rel->rfind(L'\\'); p != std::wstring::npos && p > 0; p = rel->rfind(L'\\', p - 1)) {
            std::wstring d = rel->substr(0, p);
            if (!seen.insert(ToLower(d)).second) break;  // this one, and so every ancestor, is already listed
            const size_t depth = static_cast<size_t>(std::count(d.begin(), d.end(), L'\\'));
            if (levels.size() <= depth) levels.resize(depth + 1);
            levels[depth].push_back(std::move(d));
        }
    }
    return levels;
}

// Creates root\<d> for every directory of `levels` (parents first). Directories that already exist must be real
// directories, not links (`root` itself has been checked by the caller). Newly created ones, outermost first, are
// appended to `created`.
void CreateDirectoryTree(const std::wstring& root, const std::vector<std::vector<std::wstring>>& levels, std::vector<std::wstring>* created) {
    for (const auto& level : levels) {
        std::vector<uint8_t> made(level.size(), 0);
        ParallelFor(level.size(), [&](size_t i) {
            const std::wstring d = path::Join(root, level[i]);
            if (::CreateDirectoryW(path::Long(d).c_str(), nullptr)) {
                made[i] = 1;
                return;
            }
            const DWORD e = ::GetLastError();
            if (e != ERROR_ALREADY_EXISTS) ThrowWin32(L"CreateDirectory failed: " + d, e);
            const DWORD attrs = fs::Attributes(d);
            if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) ThrowWin32(L"CreateDirectory failed: " + d, e);
            if (fs::IsLinkLike(d)) throw Failure(ErrorCode::UnsafePath, L"Link inside the install directory: " + level[i]);
        }, level.size() >= 8 ? IoThreads() : 1);
        if (created) {
            for (size_t i = 0; i < level.size(); ++i) {
                if (made[i]) created->push_back(path::Join(root, level[i]));
            }
        }
    }
}

// Lower-cased relative directories of `levels` that exist under `root` and are reached without a link. `root` itself
// has been checked by the caller; a directory is safe when its parent is and it is not a link itself.
std::unordered_set<std::wstring> SafeDirectories(const std::wstring& root, const std::vector<std::vector<std::wstring>>& levels) {
    std::unordered_set<std::wstring> safe;
    for (const auto& level : levels) {
        std::vector<uint8_t> ok(level.size(), 0);
        ParallelFor(level.size(), [&](size_t i) {
            const size_t cut = level[i].rfind(L'\\');
            if (cut != std::wstring::npos && !safe.count(ToLower(level[i].substr(0, cut)))) return;  // read-only here
            const std::wstring d = path::Join(root, level[i]);
            ok[i] = fs::IsDirectory(d) && !fs::IsLinkLike(d);
        }, level.size() >= 8 ? IoThreads() : 1);
        for (size_t i = 0; i < level.size(); ++i) {
            if (ok[i]) safe.insert(ToLower(level[i]));
        }
    }
    return safe;
}

// Appends to `out` the outermost directories under root\rel (relative to root) whose whole subtree belongs to the app:
// every file in it is in `ownedFiles`, every directory in `knownDirs` (both lower-case relative paths) and nothing is a
// link. Returns whether root\rel itself is such a directory (then nothing below it is appended). The root and its work
// folder are never candidates.
bool CollectOwnedSubtrees(const std::wstring& root, const std::wstring& rel, const std::unordered_set<std::wstring>& ownedFiles,
                          const std::unordered_set<std::wstring>& knownDirs, std::vector<std::wstring>& out) {
    bool owned = !rel.empty() && knownDirs.count(ToLower(rel)) > 0;
    std::vector<std::wstring> inner;
    WIN32_FIND_DATAW fd{};
    UniqueFind f(::FindFirstFileExW(path::Long(path::Join(root, rel.empty() ? L"*" : rel + L"\\*")).c_str(), FindExInfoBasic, &fd,
                                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH));
    if (!f.valid()) return false;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        const std::wstring child = rel.empty() ? std::wstring(fd.cFileName) : rel + L"\\" + fd.cFileName;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            if (!ownedFiles.count(ToLower(child))) owned = false;
        } else if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || (rel.empty() && EqualsIgnoreCase(fd.cFileName, kWorkDirName))) {
            owned = false;
        } else if (CollectOwnedSubtrees(root, child, ownedFiles, knownDirs, inner)) {
            inner.push_back(child);
        } else {
            owned = false;
        }
    } while (::FindNextFileW(f.get(), &fd));
    if (owned) return true;  // moves as a whole, with everything below it
    out.insert(out.end(), std::make_move_iterator(inner.begin()), std::make_move_iterator(inner.end()));
    return false;
}

// Moves the directories of `root` that belong to the app entirely (see CollectOwnedSubtrees) to the same relative
// place under `to`, one rename each instead of one per file (each costs the file system's per-file latency, which
// dominates removing or replacing an app). Every move is journaled ("backup") first. A directory that cannot be moved,
// typically because a program holds a file in it open, stays: the caller then moves its files one by one.
void MoveOwnedSubtrees(const std::wstring& root, const std::wstring& to, const std::unordered_set<std::wstring>& ownedFiles,
                       const std::unordered_set<std::wstring>& knownDirs, Journal& journal) {
    std::vector<std::wstring> dirs;
    CollectOwnedSubtrees(root, L"", ownedFiles, knownDirs, dirs);
    if (dirs.empty()) return;
    std::vector<const std::wstring*> rels;
    for (const auto& d : dirs) rels.push_back(&d);
    CreateDirectoryTree(to, ParentDirsByDepth(rels), nullptr);
    for (const auto& d : dirs) journal.Backup(path::Join(root, d), path::Join(to, d));
    journal.Flush();
    size_t moved = 0;
    for (const auto& d : dirs) {
        if (const DWORD e = fs::Move(path::Join(root, d), path::Join(to, d))) {
            log::Info(L"Folder %s is moved file by file (error %lu)", d.c_str(), e);
        } else {
            ++moved;
        }
    }
    log::Info(L"Moved %zu of %zu folders as a whole", moved, dirs.size());
}

// Creates a payload file that must not exist yet (it was journaled as "place"); large files get their space reserved up
// front. INVALID_HANDLE_VALUE with the error in GetLastError().
HANDLE CreatePayloadFile(const std::wstring& path, uint64_t size) {
    const HANDLE h = ::CreateFileW(path::Long(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h != INVALID_HANDLE_VALUE && size > (8u << 20)) {
        FILE_ALLOCATION_INFO alloc{};
        alloc.AllocationSize.QuadPart = static_cast<LONGLONG>(size);
        ::SetFileInformationByHandle(h, FileAllocationInfo, &alloc, sizeof(alloc));
    }
    return h;
}

// The installed file still has exactly this size and content (read back and hashed).
bool FileHasContent(const std::wstring& path, uint64_t size, const Sha256Digest& sha256) {
    UniqueHandle h(::CreateFileW(path::Long(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    LARGE_INTEGER actual{};
    if (!h || !::GetFileSizeEx(h.get(), &actual) || static_cast<uint64_t>(actual.QuadPart) != size) return false;
    Sha256 hash;
    std::vector<uint8_t> buffer(1u << 20);
    for (uint64_t left = size; left > 0;) {
        DWORD got = 0;
        if (!::ReadFile(h.get(), buffer.data(), static_cast<DWORD>(std::min<uint64_t>(left, buffer.size())), &got, nullptr) || got == 0) return false;
        hash.Update(buffer.data(), got);
        left -= got;
    }
    return hash.Finish() == sha256;
}

// Decoder threads for the payload: streams are independent, so up to four are decoded, hashed and written at once on
// machines with the cores for it (a stream's window can take up to 128 MiB, which caps the count).
unsigned DecodeThreads(size_t streams) noexcept {
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    return static_cast<unsigned>(std::min<size_t>({streams, 4u, std::max(1u, hw / 2)}));
}

// Creates the payload's files a little ahead of the decoder, on a few threads, so the time the file system takes to
// create each file overlaps with decoding and writing the previous ones. Paths are taken in order; at most kAhead
// handles are open but not yet taken. Every path must have been journaled ("place") before the opener is created.
class AheadOpener {
public:
    struct Request {
        const std::wstring* path;
        uint64_t size;
    };

    explicit AheadOpener(std::vector<Request> requests) : requests_(std::move(requests)), slots_(requests_.size()) {
        const unsigned threads = static_cast<unsigned>(std::min<size_t>(IoThreads(), requests_.size()));
        try {
            for (unsigned t = 0; t < threads && requests_.size() > 1; ++t) threads_.emplace_back([this] { Run(); });
        } catch (const std::system_error&) {
            // Fewer (or no) helper threads: Take() opens whatever no thread did.
        }
    }
    ~AheadOpener() {
        stop_ = true;
        taken_.store(SIZE_MAX / 2);
        taken_.notify_all();
        for (auto& t : threads_) t.join();
        for (auto& s : slots_) {
            if (s.handle != INVALID_HANDLE_VALUE) ::CloseHandle(s.handle);  // never written: the journal removes the file
        }
    }
    AheadOpener(const AheadOpener&) = delete;
    AheadOpener& operator=(const AheadOpener&) = delete;

    // The handle for request `i` (requests are taken in order). Throws if the file could not be created.
    UniqueHandle Take(size_t i) {
        Slot& s = slots_[i];
        if (threads_.empty()) {
            Open(i);
        } else {
            s.ready.wait(0, std::memory_order_acquire);
        }
        taken_.store(i + 1);
        taken_.notify_all();
        if (s.handle == INVALID_HANDLE_VALUE) ThrowWin32(L"Cannot create " + *requests_[i].path, s.error);
        UniqueHandle h(s.handle);
        s.handle = INVALID_HANDLE_VALUE;
        return h;
    }

private:
    static constexpr size_t kAhead = 64;
    struct Slot {
        HANDLE handle = INVALID_HANDLE_VALUE;
        DWORD error = 0;
        std::atomic<uint8_t> ready{0};
    };

    void Open(size_t i) {
        Slot& s = slots_[i];
        s.handle = CreatePayloadFile(*requests_[i].path, requests_[i].size);
        if (s.handle == INVALID_HANDLE_VALUE) s.error = ::GetLastError();
    }

    void Run() {
        for (;;) {
            const size_t i = next_.fetch_add(1);
            if (i >= requests_.size()) return;
            for (size_t t = taken_.load(); !stop_ && i >= t + kAhead; t = taken_.load()) taken_.wait(t);
            if (!stop_) Open(i);
            slots_[i].ready.store(1, std::memory_order_release);
            slots_[i].ready.notify_all();
        }
    }

    std::vector<Request> requests_;
    std::vector<Slot> slots_;
    std::vector<std::thread> threads_;
    std::atomic<size_t> next_{0};
    std::atomic<size_t> taken_{0};
    std::atomic<bool> stop_{false};
};

}  // namespace

// ---------------------------------------------------------------------------------------------------------------

Engine::Engine(const Package& pkg, const archive::Container& container) : pkg_(pkg), container_(container) {}

bool Engine::ScopeAllowed(Scope s) const noexcept {
    switch (pkg_.scopeMode) {
        case ScopeMode::UserOnly: return s == Scope::User;
        case ScopeMode::MachineOnly: return s == Scope::Machine;
        case ScopeMode::UserOrMachine: return true;
    }
    return false;
}

std::optional<InstalledProduct> Engine::FindExisting(bool* foreign) const {
    if (foreign) *foreign = false;
    if (auto p = FindInstalled(pkg_.appId)) return p;
    std::vector<std::wstring> keys;
    if (!pkg_.ext.adoptUninstallKey.empty()) keys.push_back(pkg_.appId);
    keys.insert(keys.end(), pkg_.ext.legacyUninstallKeys.begin(), pkg_.ext.legacyUninstallKeys.end());
    for (const auto& k : keys) {
        for (const Scope s : {Scope::Machine, Scope::User}) {
            if (!ScopeAllowed(s)) continue;
            if (auto p = QueryForeign(k, s); p && !p->installDir.empty()) {
                if (foreign) *foreign = true;
                return p;
            }
        }
    }
    return std::nullopt;
}

Existing Engine::DetectExisting() const {
    Existing e;
    e.product = FindExisting(&e.foreign);
    if (!e.product) return e;
    Version current, ours;
    if (!Version::Parse(e.product->version, current) || !Version::Parse(pkg_.version, ours)) {
        e.relation = Relation::Upgrade;  // unknown installed version: treat as an update
        return e;
    }
    const int c = Compare(ours, current);
    e.relation = c > 0 ? Relation::Upgrade : c == 0 ? Relation::Same : Relation::Downgrade;
    e.blocked = e.relation == Relation::Downgrade && !pkg_.allowDowngrade;
    return e;
}

bool Engine::SanitizeOptions(InstallOptions& o) const {
    if (!ScopeAllowed(o.scope)) return false;
    if (!o.updateChannel.empty() && !IsUpdateChannelName(o.updateChannel)) return false;
    if (!o.language.empty() && !IsLanguageTagName(o.language)) return false;
    const auto existing = FindExisting();
    if (existing && existing->scope != o.scope) return false;
    if ((!pkg_.allowCustomDir || existing) && !EqualsIgnoreCase(o.installDir, DefaultInstallDir(o.scope))) return false;
    if (!OfferVisible(pkg_.desktopShortcut)) o.desktopShortcut = OfferDefault(pkg_.desktopShortcut);
    if (!OfferVisible(pkg_.startMenuShortcut)) o.startMenuShortcut = OfferDefault(pkg_.startMenuShortcut);
    std::map<std::string, bool> choices;
    for (const auto& opt : pkg_.ext.options) choices[opt.id] = opt.defaultValue;
    for (const auto& [id, on] : o.choices) {
        if (!choices.count(id)) return false;  // only options the package defines
        choices[id] = on;
    }
    for (const auto& opt : pkg_.ext.options) {
        if (opt.required) choices[opt.id] = true;  // locked on, whatever the UI or /option says
    }
    for (const auto& [id, value] : o.inputs) {
        const InputDef* input = pkg_.ext.FindInput(id);
        if (!input || !CheckInputValue(*input, value).empty()) return false;  // unknown input or a value it does not accept
    }
    if (pkg_.variants.empty()) o.variant.clear();
    else if (o.variant.empty()) o.variant = pkg_.DefaultVariant();
    else if (!pkg_.FindVariant(o.variant)) return false;
    o.choices = std::move(choices);
    return true;
}

std::wstring Engine::DefaultInstallDir(Scope scope) const {
    if (auto p = FindExisting(); p && p->scope == scope && !p->installDir.empty()) return p->installDir;
    const std::wstring expanded = ExpandDirTemplate(scope == Scope::Machine ? pkg_.machineDirTemplate : pkg_.userDirTemplate, pkg_);
    std::wstring normalized;
    return path::ValidateAbsoluteSyntax(expanded, normalized) == path::Problem::None ? normalized : expanded;
}

uint64_t Engine::RequiredBytes(const std::string& variant) const {
    // What ends up on disk: the app's files plus the uninstaller (stub + WinUI front end + header).
    uint64_t ui = 0;
    for (const auto& s : pkg_.frontend.streams) ui += s.size;
    const Variant* v = pkg_.FindVariant(variant.empty() ? pkg_.DefaultVariant() : variant);
    return (v ? v->bytes : pkg_.payload.totalRaw) + container_.OverlayStart() + ui;
}

DirCheck Engine::CheckInstallDir(const std::wstring& dir, Scope scope, bool probeWritable) const {
    DirCheck r;
    r.requiredBytes = RequiredBytes();
    r.problem = path::ValidateAbsoluteSyntax(dir, r.normalized);
    if (r.problem != path::Problem::None) return r;
    const std::wstring& d = r.normalized;
    r.freeBytes = fs::FreeSpace(d);

    if (IsProtectedLocation(d)) return r.problem = path::Problem::Protected, r;
    if (fs::HasLinkInPath(d)) return r.problem = path::Problem::Reparse, r;

    const auto existing = FindExisting();
    if (existing && !existing->installDir.empty() && !EqualsIgnoreCase(existing->installDir, d)) {
        return r.problem = path::Problem::Locked, r;
    }
    const bool ourInstall = existing && EqualsIgnoreCase(existing->installDir, d);

    const DWORD attrs = fs::Attributes(d);
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) return r.problem = path::Problem::NotEmpty, r;
        if (!ourInstall && !fs::IsDirectoryEmpty(d)) {
            // Another installation lives here: never mix two apps in one folder.
            if (fs::Exists(path::Join(d, kRecordName)) || fs::Exists(path::Join(d, kUninstallerName))) {
                return r.problem = path::Problem::OtherApp, r;
            }
            // Otherwise allow it (e.g. user data kept by a previous uninstall) as long as setup would not overwrite a
            // single file it does not own. Preserved files are expected to be there already. An older version that
            // Windows Installer installed (install.legacyMsi) is removed before the files are written, so its files do
            // not count; whatever it leaves behind is replaced like any other file (journaled).
            const bool replacingMsi = HasLegacyMsi(pkg_.ext) && !FindMsiProducts(pkg_.ext.legacyMsiProductCodes, pkg_.ext.legacyMsiUpgradeCodes).empty();
            for (const auto& f : pkg_.payload.files) {
                if (replacingMsi) break;
                if (!f.preserve && fs::Exists(path::Join(d, f.path))) return r.problem = path::Problem::NotEmpty, r;
            }
            // A per-machine install runs with administrator rights later (the app, its services, elevated actions, the
            // uninstaller). Into a folder that already holds files, only when nobody but administrators can have put
            // them there or change them: its permissions are kept (the files in it may rely on them), so they must be
            // safe already. A new or empty folder gets the protected permissions instead.
            if (scope == Scope::Machine && !security::IsAdministratorControlled(d)) return r.problem = path::Problem::Insecure, r;
        }
    }
    if (scope == Scope::User && probeWritable && !ProbeWritable(d)) return r.problem = path::Problem::NotWritable, r;
    constexpr uint64_t kMargin = 4u << 20;  // staging metadata, journal, file-system slack
    if (r.freeBytes != 0 && r.freeBytes < r.requiredBytes + kMargin) return r.problem = path::Problem::Space, r;
    return r;
}

void Engine::RecoverPending(Scope scope) const {
    const auto pending = GetPending(pkg_.appId, scope);
    if (!pending) return;
    const std::wstring& dir = *pending;
    const std::wstring workDir = path::Join(dir, kWorkDirName);
    const auto entries = ReadJournal(path::Join(workDir, L"journal.jsonl"));
    log::Warn(L"Found an unfinished operation in %s (%zu journal entries); recovering", dir.c_str(), entries.size());
    bool clean = true;
    if (!entries.empty()) {
        const json::Value& begin = entries.front();
        const bool matches = begin["op"].asString() == "begin" && EqualsIgnoreCase(begin["appId"].asWide(), pkg_.appId) &&
                             EqualsIgnoreCase(begin["dir"].asWide(), dir);
        if (matches && !JournalCommitted(entries)) {
            const auto stats = Rollback(entries, dir, scope, pkg_.appId);
            log::Info(L"Recovery rollback: %u undone, %u failed", stats.undone, stats.failed);
            clean = stats.failed == 0;
            if (!clean) RewriteJournal(path::Join(workDir, L"journal.jsonl"), stats.remaining);
        }
    }
    if (clean && fs::IsDirectory(workDir) && !fs::IsLinkLike(workDir)) fs::DeleteTree(workDir);
    if (fs::IsDirectory(dir) && fs::IsDirectoryEmpty(dir)) ::RemoveDirectoryW(path::Long(dir).c_str());
    ClearPending(pkg_.appId, scope);
}

void Engine::InstallPayload(const std::wstring& dir, const std::wstring& backup, Journal& journal, Reporter& rep,
                            const std::atomic<bool>& cancel, std::vector<RecordFile>& recordFiles, const InstallRecord* oldRecord) {
    // Files are decoded straight to their final location (renames are expensive on Windows because file-system filters
    // inspect each one). Safety comes from the write-ahead journal: an existing file is first moved to the backup
    // folder (journal "backup"), a new file is announced before it is created (journal "place"), so a failure, cancel or
    // crash at any point rolls back to exactly the previous state.
    //
    // The per-file file-system work is done in bulk and from several threads (see AheadOpener), in an order that keeps
    // the journal ahead of every change: (u) on an update, files the installed version already has with the same
    // content are left where they are; (0) folders that hold nothing but the app's other files go to the backup folder
    // with one rename each; (1) directories, journaled once created; (2) existing targets inspected; (3) every replaced
    // file journaled ("backup"), then all of them moved to the backup folder; (4) every new file journaled ("place") -
    // none of these paths holds a previous file any more, so rolling back a "place" never deletes anything but our own
    // bytes; (5) the streams that hold a file to write decoded, on several threads when there are several such streams.
    // Rolled back in reverse, this deletes the new files, removes the folders created in (1), moves the replaced files
    // back and finally the folders of (0) - into places that are empty again by then. Unchanged files are never touched.
    const auto& files = pkg_.payload.files;
    struct Placement {
        const FileInfo* file = nullptr;
        std::wstring target;     // final location
        std::wstring writePath;  // where the new bytes go: the target, or a side file moved over it at the next restart
        std::wstring saved;      // backup location of the file it replaces, if there is one
        DWORD attrs = INVALID_FILE_ATTRIBUTES;  // of the existing target
        DWORD moveError = 0;
        bool discard = false;  // preserved user data that already exists: keep the user's copy
        bool keep = false;     // the installed version has this exact file and it is unchanged on disk
        [[nodiscard]] bool writes() const noexcept { return !discard && !keep; }
    };
    std::vector<Placement> plan;
    std::vector<size_t> planOf(files.size(), SIZE_MAX);  // file index -> plan index
    for (size_t i = 0; i < files.size(); ++i) {
        if (!Selected(files[i])) continue;
        planOf[i] = plan.size();
        plan.push_back({&files[i], path::Join(dir, files[i].path)});
    }
    std::vector<const std::wstring*> rels;
    rels.reserve(plan.size());
    for (const auto& p : plan) rels.push_back(&p.file->path);
    const auto dirLevels = ParentDirsByDepth(rels);

    // (u) Unchanged files: recorded by the installed version with the same size and SHA-256, and still so on disk (read
    // back: a damaged or edited file is replaced as usual). Attributes must match too, so nothing needs changing.
    if (oldRecord) {
        std::unordered_map<std::wstring, const RecordFile*> recorded;
        for (const auto& f : oldRecord->files) recorded.emplace(ToLower(f.path), &f);
        std::atomic<size_t> kept{0};
        ParallelFor(plan.size(), [&](size_t i) {
            Placement& p = plan[i];
            const FileInfo& f = *p.file;
            if (f.preserve) return;
            const auto it = recorded.find(ToLower(f.path));
            if (it == recorded.end() || it->second->size != f.size || it->second->sha256 != f.sha256) return;
            const DWORD attrs = fs::Attributes(p.target);
            constexpr DWORD kKept = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN;
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) || fs::IsLinkLike(p.target)) return;
            if ((attrs & kKept) != (f.attributes & kKept)) return;
            if (!FileHasContent(p.target, f.size, f.sha256)) return;
            p.keep = true;
            kept.fetch_add(1, std::memory_order_relaxed);
        }, plan.size() >= 16 ? IoThreads() : 1);
        log::Info(L"%zu of %zu files are unchanged and stay in place", kept.load(), plan.size());
    }
    ThrowIfCancelled(cancel);

    // (0) Folders of the installed version that contain only files this update replaces or drops (never preserved
    // files, unchanged files, files of other programs or the user's own).
    {
        std::unordered_set<std::wstring> owned, keep;
        std::vector<std::wstring> allFiles;
        const auto add = [&](const std::wstring& rel, bool stays) {
            allFiles.push_back(rel);
            (stays ? keep : owned).insert(ToLower(rel));
        };
        for (const auto& p : plan) add(p.file->path, p.file->preserve || p.keep);
        std::vector<std::wstring> extraDirs = pkg_.payload.directories;
        if (oldRecord) {
            for (const auto& f : oldRecord->files) add(f.path, f.preserve);
            extraDirs.insert(extraDirs.end(), oldRecord->directories.begin(), oldRecord->directories.end());
        }
        for (const auto& k : keep) owned.erase(k);
        std::unordered_set<std::wstring> known;
        for (const auto& d : ImpliedDirectories(allFiles, extraDirs)) known.insert(ToLower(d));
        if (!owned.empty()) MoveOwnedSubtrees(dir, backup, owned, known, journal);
    }

    // (1) Directories, parents first; existing ones must not be links.
    std::vector<std::wstring> createdDirs;
    CreateDirectoryTree(dir, dirLevels, &createdDirs);
    for (const auto& d : createdDirs) journal.Mkdir(d);

    // (2) What is already there.
    ParallelFor(plan.size(), [&](size_t i) {
        Placement& p = plan[i];
        if (p.keep) return;
        p.attrs = fs::Attributes(p.target);
        if (p.attrs == INVALID_FILE_ATTRIBUTES) return;
        if (p.file->preserve) {
            p.discard = true;
        } else if ((p.attrs & FILE_ATTRIBUTE_DIRECTORY) || fs::IsLinkLike(p.target)) {
            throw Failure(ErrorCode::UnsafePath, L"Target is a directory or link: " + p.file->path);
        } else {
            p.saved = path::Join(backup, p.file->path);
        }
    }, plan.size() >= 16 ? IoThreads() : 1);

    // (3) Files being replaced go to the backup folder.
    std::vector<size_t> replaced;
    std::vector<const std::wstring*> replacedRels;
    for (size_t i = 0; i < plan.size(); ++i) {
        if (plan[i].saved.empty()) continue;
        replaced.push_back(i);
        replacedRels.push_back(&plan[i].file->path);
    }
    if (!replaced.empty()) {
        CreateDirectoryTree(backup, ParentDirsByDepth(replacedRels), nullptr);
        for (const size_t i : replaced) journal.Backup(plan[i].target, plan[i].saved);
        journal.Flush();
        ParallelFor(replaced.size(), [&](size_t k) {
            Placement& p = plan[replaced[k]];
            if (p.attrs & FILE_ATTRIBUTE_READONLY) ::SetFileAttributesW(path::Long(p.target).c_str(), p.attrs & ~FILE_ATTRIBUTE_READONLY);
            p.moveError = fs::Move(p.target, p.saved);
        }, replaced.size() >= 16 ? IoThreads() : 1);
        for (const size_t i : replaced) {
            Placement& p = plan[i];
            if (p.moveError == 0) continue;
            if (!InUse(p.moveError) || !pkg_.ext.rebootForLockedFiles || !security::IsElevated()) ThrowMove(p.moveError, L"Cannot replace " + p.target);
            p.writePath = p.target + L".fsetup-" + RandomToken().substr(0, 8);
            pendingReplace_.emplace_back(p.writePath, p.target);
            log::Warn(L"%s is in use; it is replaced at the next restart", p.target.c_str());
        }
    }
    ThrowIfCancelled(cancel);

    // (4) Every file about to be created, journaled before any of them is.
    for (auto& p : plan) {
        if (!p.writes()) continue;
        if (p.writePath.empty()) p.writePath = p.target;
        journal.Place(p.writePath);
    }
    journal.Flush();

    // (5) Decode, verify and write the streams that hold a file to write. A stream whose files are all unchanged,
    // preserved or another variant's is not read at all; in a stream that is read, every file's hash is checked, also
    // of the ones that are not written, and the stream's own hash at its end.
    struct Job {
        uint32_t stream;
        size_t begin, end;  // file index range
    };
    std::vector<Job> jobs;
    uint64_t skippedBytes = 0;
    for (size_t index = 0; index < files.size();) {
        const uint32_t s = files[index].stream;
        size_t end = index;
        bool needed = false;
        uint64_t bytes = 0;
        for (; end < files.size() && files[end].stream == s; ++end) {
            if (planOf[end] == SIZE_MAX) continue;
            needed = needed || plan[planOf[end]].writes();
            bytes += files[end].size;
        }
        if (needed) jobs.push_back({s, index, end});
        else skippedBytes += bytes;
        index = end;
    }
    const unsigned threads = DecodeThreads(jobs.size());
    if (jobs.size() > 0) log::Info(L"Decoding %zu of %zu streams on %u thread(s)", jobs.size(), pkg_.payload.streams.size(), threads);

    // One decoder per thread; with a single thread the files are created ahead of it (AheadOpener), in order.
    std::optional<AheadOpener> opener;
    if (threads <= 1) {
        std::vector<AheadOpener::Request> requests;
        for (const auto& job : jobs) {
            for (size_t i = job.begin; i < job.end; ++i) {
                if (planOf[i] != SIZE_MAX && plan[planOf[i]].writes()) requests.push_back({&plan[planOf[i]].writePath, files[i].size});
            }
        }
        opener.emplace(std::move(requests));
    }
    size_t nextRequest = 0;

    const uint64_t total = std::max<uint64_t>(pkg_.payload.totalRaw, 1);
    std::atomic<uint64_t> done{skippedBytes};
    std::atomic<unsigned> placed{0};
    std::atomic<bool> abort{false};
    std::mutex progressLock;
    std::exception_ptr firstError;
    std::mutex errorLock;
    const auto progressed = [&](uint64_t n, const std::wstring& path) {
        const uint64_t now = done.fetch_add(n, std::memory_order_relaxed) + n;
        if (progressLock.try_lock()) {
            rep.Update(0.02 + 0.93 * (static_cast<double>(now) / static_cast<double>(total)), path);
            progressLock.unlock();
        }
    };
    const auto decode = [&](const Job& job) {
        constexpr size_t kChunk = 1u << 20;
        auto buffer = std::make_unique<uint8_t[]>(kChunk);
        const StreamInfo& si = pkg_.payload.streams[job.stream];
        archive::StreamReader reader(container_, si.offset, si.size, si.rawSize, si.sha256);
        for (size_t i = job.begin; i < job.end; ++i) {
            ThrowIfCancelled(cancel);
            if (abort.load(std::memory_order_relaxed)) throw Failure(ErrorCode::Cancelled, L"Stopped after an error in another stream");
            const FileInfo& f = files[i];
            const Placement* p = planOf[i] == SIZE_MAX ? nullptr : &plan[planOf[i]];
            UniqueHandle h;
            if (p && p->writes()) {
                if (opener) {
                    h = opener->Take(nextRequest++);
                } else {
                    h.reset(CreatePayloadFile(p->writePath, f.size));
                    if (!h) ThrowWin32(L"Cannot create " + p->writePath);
                }
            }
            // Another variant's file in a shared stream is decoded (the stream hash covers it) and dropped; so are the
            // unchanged and preserved files in a stream that is read anyway, after their hash is checked. A filtered
            // file is unfiltered on the way (Archive/pefilter.h); the filter may hold back up to 4 bytes per chunk.
            Sha256 hash;
            archive::BranchFilterState filter(p ? f.filter : archive::BranchFilter::None, false);
            size_t carry = 0;
            for (uint64_t remaining = f.size; remaining > 0 || carry > 0;) {
                ThrowIfCancelled(cancel);
                const size_t want = static_cast<size_t>(std::min<uint64_t>(remaining, kChunk - carry));
                size_t got = 0;
                while (got < want) {
                    const size_t n = reader.Read(buffer.get() + carry + got, want - got);
                    if (n == 0) throw Failure(ErrorCode::PackageCorrupt, L"Stream ended early in " + f.path);
                    got += n;
                }
                remaining -= got;
                const size_t avail = carry + got;
                const size_t ready = filter.Process(buffer.get(), avail, remaining == 0);
                if (p) hash.Update(buffer.get(), ready);
                if (h && ready > 0) {
                    DWORD written = 0;
                    if (!::WriteFile(h.get(), buffer.get(), static_cast<DWORD>(ready), &written, nullptr) || written != ready) {
                        ThrowWin32(L"Write failed for " + p->target);
                    }
                }
                memmove(buffer.get(), buffer.get() + ready, avail - ready);
                carry = avail - ready;
                if (p) progressed(got, f.path);
            }
            h.reset();
            if (!p) continue;
            if (hash.Finish() != f.sha256) throw Failure(ErrorCode::PackageCorrupt, L"Checksum mismatch for " + f.path);
            if (p->writes() && f.attributes) ::SetFileAttributesW(path::Long(p->writePath).c_str(), f.attributes);
            if (p->writes() && faultAfter_ != 0 && placed.fetch_add(1) + 1 >= faultAfter_) throw Failure(ErrorCode::IoError, L"Injected fault (test hook)");
        }
        uint8_t extra = 0;
        if (reader.Read(&extra, 1) != 0) throw Failure(ErrorCode::PackageCorrupt, L"Stream carries unexpected data");
    };
    try {
        ParallelFor(jobs.size(), [&](size_t k) {
            try {
                decode(jobs[k]);
            } catch (...) {
                {
                    std::lock_guard lock(errorLock);
                    if (!firstError) firstError = std::current_exception();
                }
                abort = true;
                throw;
            }
        }, threads);
    } catch (...) {
        if (firstError) std::rethrow_exception(firstError);
        throw;
    }
    for (const auto& p : plan) recordFiles.push_back({p.file->path, p.file->size, p.file->sha256, p.file->preserve});
}
void Engine::WriteUninstaller(const std::wstring& dest) const {
    if (!pkg_.uninstallerImage.header.empty()) {
        try {
            WriteSignedUninstaller(dest);
            return;
        } catch (const Failure& f) {
            log::Warn(L"The signed uninstaller could not be reproduced (%s); writing an unsigned one", f.detail().c_str());
        }
    }
    WriteUninstallerFile(dest, nullptr);
}

void Engine::WriteSignedUninstaller(const std::wstring& dest) const {
    // Same bytes as the builder signed: stub + front-end streams + the stored header + footer. Then the checksum and the
    // security directory are set and the certificate table is appended; the result must hash to the recorded value.
    WriteUninstallerFile(dest, &pkg_.uninstallerImage.header);
    UniqueHandle h(::CreateFileW(path::Long(dest).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h) ThrowWin32(L"Cannot open the uninstaller");
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(h.get(), &size) || size.QuadPart > 0xFFFFFFFFLL || size.QuadPart % 8 != 0) throw Failure(ErrorCode::Internal, L"Unexpected uninstaller size");
    uint8_t head[4096] = {};
    DWORD got = 0;
    if (!::ReadFile(h.get(), head, sizeof(head), &got, nullptr) || got < 512) ThrowWin32(L"Cannot read the uninstaller");
    const uint32_t peOffset = *reinterpret_cast<const uint32_t*>(head + 0x3C);
    if (peOffset < 0x40 || peOffset > got - 24 - 2 - 160 || memcmp(head + peOffset, "PE\0\0", 4) != 0) throw Failure(ErrorCode::Internal, L"Uninstaller is not a PE file");
    const uint32_t optional = peOffset + 24;
    const uint16_t magic = *reinterpret_cast<const uint16_t*>(head + optional);
    const uint32_t security = optional + (magic == 0x20B ? 112u : 96u) + 4 * 8;
    if ((magic != 0x20B && magic != 0x10B) || security + 8 > got) throw Failure(ErrorCode::Internal, L"Unknown PE optional header");
    const uint32_t checksum = pkg_.uninstallerImage.checksum;
    const uint32_t dir[2] = {static_cast<uint32_t>(size.QuadPart), static_cast<uint32_t>(pkg_.uninstallerImage.certificates.size())};
    const auto writeAt = [&](uint64_t offset, const void* data, DWORD bytes) {
        LARGE_INTEGER at{};
        at.QuadPart = static_cast<LONGLONG>(offset);
        DWORD written = 0;
        if (!::SetFilePointerEx(h.get(), at, nullptr, FILE_BEGIN) || !::WriteFile(h.get(), data, bytes, &written, nullptr) || written != bytes) {
            ThrowWin32(L"Cannot write the uninstaller");
        }
    };
    writeAt(optional + 64, &checksum, sizeof(checksum));
    writeAt(security, dir, sizeof(dir));
    writeAt(static_cast<uint64_t>(size.QuadPart), pkg_.uninstallerImage.certificates.data(), static_cast<DWORD>(pkg_.uninstallerImage.certificates.size()));
    ::FlushFileBuffers(h.get());
    LARGE_INTEGER start{};
    ::SetFilePointerEx(h.get(), start, nullptr, FILE_BEGIN);
    Sha256 hash;
    std::vector<uint8_t> buffer(1u << 20);
    while (::ReadFile(h.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) && got > 0) hash.Update(buffer.data(), got);
    if (hash.Finish() != pkg_.uninstallerImage.sha256) throw Failure(ErrorCode::Internal, L"checksum mismatch");
    log::Info(L"Wrote the signed uninstaller");
}

void Engine::WriteUninstallerFile(const std::wstring& dest, const std::string* fixedHeader) const {
    UniqueHandle h(::CreateFileW(path::Long(dest).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h) ThrowWin32(L"Cannot create uninstaller");
    uint64_t pos = 0;
    const auto write = [&](const void* data, size_t size) {
        DWORD written = 0;
        if (!::WriteFile(h.get(), data, static_cast<DWORD>(size), &written, nullptr) || written != size) {
            ThrowWin32(L"Cannot write uninstaller");
        }
        pos += size;
    };
    const auto pad8 = [&] {
        static constexpr uint8_t zeros[8] = {};
        if (pos % 8) write(zeros, 8 - static_cast<size_t>(pos % 8));
    };

    container_.CopyStubTo(h.get());
    pos = container_.OverlayStart();
    pad8();
    const uint64_t overlayStart = pos;

    // Copy the WinUI front-end streams verbatim (they are already verified by hash whenever they are used).
    json::Value header = pkg_.raw;
    header.set("kind", "uninstaller");
    json::Value emptySet;
    emptySet.set("streams", json::Value::MakeArray());
    emptySet.set("files", json::Value::MakeArray());
    emptySet.set("directories", json::Value::MakeArray());
    header.set("payload", emptySet);
    header.set("redist", json::Value());            // bundled prerequisites stay behind
    header.set("uninstallerImage", json::Value());  // describes this very file
    if (pkg_.raw["frontend"].isObject()) {
        json::Value frontend = pkg_.raw["frontend"];
        json::Value streams = json::Value::MakeArray();
        std::vector<uint8_t> buffer(1u << 20);
        for (size_t i = 0; i < pkg_.frontend.streams.size(); ++i) {
            const StreamInfo& s = pkg_.frontend.streams[i];
            json::Value entry = pkg_.raw["frontend"]["streams"].array()[i];
            entry.set("offset", pos - overlayStart);
            streams.push(entry);
            uint64_t left = s.size, at = container_.OverlayStart() + s.offset;
            while (left > 0) {
                const size_t n = static_cast<size_t>(std::min<uint64_t>(left, buffer.size()));
                container_.ReadAt(at, buffer.data(), n);
                write(buffer.data(), n);
                at += n;
                left -= n;
            }
            pad8();
        }
        frontend.set("streams", streams);
        header.set("frontend", frontend);
    }

    const std::string json = fixedHeader ? *fixedHeader : json::Serialize(header);
    archive::Footer footer{};
    memcpy(footer.magic, archive::kMagic, sizeof(footer.magic));
    footer.version = archive::kFormatVersion;
    footer.flags = 0;  // the stub carries no compressor; the header is small and stored as is
    footer.overlayStart = overlayStart;
    footer.headerOffset = pos - overlayStart;
    footer.headerSize = json.size();
    footer.headerRawSize = json.size();
    const Sha256Digest digest = Sha256::Of({reinterpret_cast<const uint8_t*>(json.data()), json.size()});
    memcpy(footer.headerSha256, digest.data(), digest.size());
    write(json.data(), json.size());
    pad8();
    write(&footer, sizeof(footer));
    ::FlushFileBuffers(h.get());
}

// ---------------------------------------------------------------------------------------------------------------
// 1.2 helpers

std::map<std::string, std::wstring> Engine::EffectiveInputs(const InstallOptions& o, const InstallRecord* previous) const {
    for (const auto& [id, value] : o.inputs) {
        if (!pkg_.ext.FindInput(id)) throw Failure(ErrorCode::InvalidArguments, L"Unknown input " + Utf8ToWide(id));
    }
    std::map<std::string, std::wstring> values;
    for (const auto& input : pkg_.ext.inputs) {
        std::wstring value = input.defaultValue;
        if (previous) {
            if (auto it = previous->inputs.find(input.id); it != previous->inputs.end()) value = it->second;
        }
        if (auto it = o.inputs.find(input.id); it != o.inputs.end()) value = it->second;
        if (const std::wstring problem = CheckInputValue(input, value); !problem.empty()) {
            throw Failure(ErrorCode::InvalidArguments, input.label.Get(L"en-US", Utf8ToWide(input.id)) + L": " + problem);
        }
        values[input.id] = value;
    }
    return values;
}

std::vector<Engine::ShortcutPlan> Engine::PlanShortcuts(const std::wstring& dir, Scope scope, bool startMenu, bool desktop,
                                                        const std::map<std::string, bool>& choices, const PlaceholderContext& ctx) const {
    std::vector<ShortcutPlan> plans;
    const auto folders = ShortcutFolders(scope);  // [0] = Start menu programs, [1] = desktop
    const auto add = [&](std::wstring link, ShortcutSpec spec) {
        if (!IsAllowedShortcutPath(link, scope)) {
            log::Warn(L"Shortcut %s is not in an allowed folder; skipped", link.c_str());
            return;
        }
        // A later definition with the same path wins.
        plans.erase(std::remove_if(plans.begin(), plans.end(), [&](const ShortcutPlan& p) { return EqualsIgnoreCase(p.link, link); }), plans.end());
        plans.push_back({std::move(link), std::move(spec)});
    };
    if (!pkg_.mainExecutable.empty()) {
        ShortcutSpec main;
        main.target = path::Join(dir, pkg_.mainExecutable);
        main.workingDir = dir;
        main.description = pkg_.description;
        main.appUserModelId = pkg_.ext.appUserModelId;
        main.toastActivatorClsid = pkg_.ext.toastActivatorClsid;
        const std::wstring linkName = ShortcutName(pkg_);
        // install.startMenuFolder: "Programs\<Folder>\<App>.lnk", like installers that create a program group.
        const std::wstring startFolder = folders[0].empty() || pkg_.ext.startMenuFolder.empty() ? folders[0] : path::Join(folders[0], pkg_.ext.startMenuFolder);
        if (startMenu && !startFolder.empty()) add(path::Join(startFolder, linkName), main);
        if (desktop && !folders[1].empty()) add(path::Join(folders[1], linkName), main);
    }
    for (const auto& s : pkg_.ext.shortcuts) {
        if (!OptionSelected(pkg_.ext, s.ifOption, choices)) continue;
        std::wstring folder;
        switch (s.location) {
            case ShortcutDef::Location::StartMenu: folder = folders[0].empty() || s.folder.empty() ? folders[0] : path::Join(folders[0], s.folder); break;
            case ShortcutDef::Location::Desktop: folder = folders[1]; break;
            case ShortcutDef::Location::Startup: folder = StartupFolder(scope); break;
        }
        if (folder.empty()) continue;
        ShortcutSpec spec;
        spec.target = path::Join(dir, s.target);
        spec.arguments = QuoteArguments(s.args, ctx);
        spec.workingDir = s.workingDir.empty() ? path::Parent(spec.target) : path::Join(dir, s.workingDir);
        spec.description = s.description.empty() ? pkg_.description : s.description;
        if (!s.icon.empty()) spec.icon = path::Join(dir, s.icon);
        spec.iconIndex = s.iconIndex;
        spec.appUserModelId = s.appUserModelId;
        add(path::Join(folder, s.name + L".lnk"), std::move(spec));
    }
    return plans;
}

void Engine::WriteConfigFiles(bool insideInstallDir, const std::wstring& dir, const std::map<std::string, bool>& choices, const PlaceholderContext& ctx,
                              Journal* journal, const std::wstring& backup, std::vector<RecordFile>* recordFiles, Outcome& out) const {
    int index = 0;
    for (const auto& c : pkg_.ext.configFiles) {
        if (!OptionSelected(pkg_.ext, c.ifOption, choices)) continue;
        const bool inside = c.path.empty() || c.path.front() != L'{';
        if (inside != insideInstallDir) continue;
        if (!inside) {
            // App data folders: after the commit, not journaled; a failure leaves the app installed with a warning.
            const std::wstring file = ExpandDataTemplate(c.path);
            try {
                if (file.empty()) throw Failure(ErrorCode::UnsafePath, L"invalid path " + c.path);
                WriteConfigFile(c, file, ctx);
            } catch (const Failure& f) {
                out.warnings.push_back(L"Could not write " + c.path + L": " + f.detail());
            }
            continue;
        }
        const std::wstring file = path::Join(dir, c.path);
        if (!path::IsStrictlyUnder(file, dir) || fs::HasLinkInPath(path::Parent(file))) throw Failure(ErrorCode::UnsafePath, L"Config file outside the install folder: " + c.path);
        if (fs::Exists(file)) {
            const std::wstring saved = path::Join(backup, L"~config" + std::to_wstring(index++) + L".bak");
            journal->Backup(file, saved);
            if (!::CopyFileW(path::Long(file).c_str(), path::Long(saved).c_str(), TRUE)) ThrowWin32(L"Cannot back up " + file);
        } else {
            journal->Place(file);
        }
        WriteConfigFile(c, file, ctx);
        if (recordFiles) {
            // A payload file that was edited is recorded as it is now (Repair compares against this).
            for (auto& rf : *recordFiles) {
                if (!EqualsIgnoreCase(rf.path, c.path)) continue;
                const std::vector<uint8_t> bytes = fs::ReadAll(file, 64u << 20);
                rf.size = bytes.size();
                rf.sha256 = Sha256::Of(bytes);
            }
        }
    }
}

namespace {

// install.lockedFiles "reboot": hands the files still in use to Windows to replace or delete at the next restart.
void ScheduleRebootOperations(const std::vector<std::pair<std::wstring, std::wstring>>& replace, const std::vector<std::wstring>& remove,
                              const std::wstring& root, Outcome& out) {
    for (const auto& [from, to] : replace) {
        if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_DELAY_UNTIL_REBOOT)) {
            out.rebootRequired = true;
        } else {
            out.warnings.push_back(L"Could not schedule " + to + L" to be replaced at the next restart");
        }
    }
    std::vector<std::wstring> dirs;
    for (const auto& file : remove) {
        if (!::MoveFileExW(file.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT)) continue;
        out.rebootRequired = true;
        for (std::wstring d = path::Parent(file); !d.empty() && path::IsSameOrUnder(d, root); d = path::Parent(d)) {
            if (std::none_of(dirs.begin(), dirs.end(), [&](const std::wstring& x) { return EqualsIgnoreCase(x, d); })) dirs.push_back(d);
            if (EqualsIgnoreCase(d, root)) break;
        }
    }
    // Folders after their files, deepest first (removed at boot only if they are empty by then).
    std::sort(dirs.begin(), dirs.end(), [](const std::wstring& a, const std::wstring& b) { return a.size() > b.size(); });
    for (const auto& d : dirs) ::MoveFileExW(d.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    if (out.rebootRequired) log::Warn(L"Some files are replaced or removed at the next restart");
}

std::vector<EnvironmentItem> PlannedEnvironment(const Package& pkg, const std::map<std::string, bool>& choices, const PlaceholderContext& ctx) {
    std::vector<EnvironmentItem> items;
    for (const auto& d : pkg.ext.environment) {
        if (OptionSelected(pkg.ext, d.ifOption, choices)) items.push_back({d.name, ExpandPlaceholders(d.value, ctx)});
    }
    return items;
}

std::map<std::string, std::wstring> Remembered(const Package& pkg, const std::map<std::string, std::wstring>& inputs) {
    std::map<std::string, std::wstring> out;
    for (const auto& i : pkg.ext.inputs) {
        if (i.remember && i.type != InputDef::Type::Password) {
            if (auto it = inputs.find(i.id); it != inputs.end()) out[i.id] = it->second;
        }
    }
    return out;
}

std::vector<FirewallRule> PlannedFirewall(const Package& pkg, const std::wstring& dir, const std::map<std::string, bool>& choices) {
    std::vector<FirewallRule> rules;
    for (const auto& f : pkg.ext.firewall) {
        if (OptionSelected(pkg.ext, f.ifOption, choices)) rules.push_back({f, path::Join(dir, f.program)});
    }
    return rules;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Actions

bool Engine::ElevatedCleanupApplies() const {
    return !pkg_.ext.elevatedCleanup.Empty() && AnyExists(pkg_.ext.elevatedCleanup.ifExists);
}

void Engine::RunElevatedCleanup(Outcome& out) const {
    const ElevatedCleanup& c = pkg_.ext.elevatedCleanup;
    log::Info(L"Undoing changes the app made with administrator rights");
    for (const auto& s : c.traceSessions) {
        if (!StopTraceSession(s)) out.warnings.push_back(L"Trace session " + s + L" could not be removed");
    }
    for (const auto& t : c.scheduledTasks) DeleteScheduledTask(t);
    for (const auto& a : c.serviceAccess) {
        if (!RemoveServiceAccess(a)) out.warnings.push_back(L"Access to service " + a.service + L" could not be reset");
    }
    for (const auto& d : c.removeData) RemoveDataPath(d);
    for (const auto& k : c.removeRegistryKeys) DeleteRegistryKey(k);
}
void Engine::RunCloseCommand(const std::wstring& dir) const {
    if (pkg_.ext.closeCommand.empty() || dir.empty()) return;
    const std::wstring exe = path::Join(dir, pkg_.ext.closeCommand);
    if (!path::IsStrictlyUnder(exe, dir) || !fs::Exists(exe) || fs::HasLinkInPath(path::Parent(exe))) return;
    if (RunningProcesses({path::FileName(exe)}).empty()) return;  // nothing to close
    log::Info(L"Asking the app to exit: %s", pkg_.ext.closeCommand.c_str());
    const ActionResult r = RunProgram(exe, pkg_.ext.closeCommandArgs, 30);
    if (!r.ok) log::Warn(L"%s", r.detail.c_str());
}
void Engine::RunActions(Action::When when, const std::wstring& dir, const std::map<std::string, bool>& choices, Outcome& out,
                        const std::set<std::string>* onlyOptions, const PlaceholderContext* ctx) const {
    for (const Action& a : pkg_.ext.actions) {
        if (a.when != when) continue;
        if (onlyOptions && (a.ifOption.empty() || !onlyOptions->count(a.ifOption))) continue;
        if (!OptionSelected(pkg_.ext, a.ifOption, choices)) continue;
        if (a.skipIfInstalled && RegistryVersionAtLeast(*a.skipIfInstalled)) {
            log::Info(L"Skipping %s: the required version is already installed", a.run.c_str());
            continue;
        }
        const std::wstring exe = path::Join(dir, a.run);
        if (!path::IsStrictlyUnder(exe, dir) || !fs::Exists(exe) || fs::HasLinkInPath(path::Parent(exe))) {
            throw Failure(ErrorCode::UnsafePath, L"Action target is not a file inside the install directory: " + a.run);
        }
        log::Info(L"Running %s (%zu argument(s))", a.run.c_str(), a.args.size());
        const auto succeeded = [&](const ActionResult& res) {
            return res.ok && std::find(a.successExitCodes.begin(), a.successExitCodes.end(), res.exitCode) != a.successExitCodes.end();
        };
        const auto expand = [&](std::vector<std::wstring> args) {
            if (ctx) {
                for (auto& x : args) x = ExpandPlaceholders(x, *ctx);
            }
            return args;
        };
        ActionResult r = RunProgram(exe, expand(a.args), a.timeoutSeconds, false, true);
        if (!succeeded(r) && a.fallbackArgs) {
            // e.g. a driver installer whose silent mode failed: give the user its own (visible) UI.
            log::Warn(L"%s did not succeed (%s); retrying with its fallback arguments", a.run.c_str(),
                      r.ok ? Printf(L"exit code %lld", static_cast<long long>(r.exitCode)).c_str() : r.detail.c_str());
            r = RunProgram(exe, expand(*a.fallbackArgs), 1800, true, true);
        }
        if (!succeeded(r) && !a.fallbackRunValue.empty()) {
            if (WriteRunValue(a.fallbackRunValue, exe, a.fallbackRunArgs)) {
                log::Warn(L"%s did not succeed; registered Run value %s instead", a.run.c_str(), a.fallbackRunValue.c_str());
                continue;
            }
        }
        const bool ok = succeeded(r);
        if (ok) {
            log::Info(L"%s finished (exit code %lld)", a.run.c_str(), static_cast<long long>(r.exitCode));
            continue;
        }
        const std::wstring what = a.name.Get(L"en-US", path::FileName(a.run)) +
                                  (r.ok ? Printf(L" returned exit code %lld", static_cast<long long>(r.exitCode)) : L": " + r.detail);
        if (a.onFailure == Action::OnFailure::Fail) throw Failure(ErrorCode::Failed, what);
        log::Warn(L"%s", what.c_str());
        if (a.onFailure == Action::OnFailure::Warn) out.warnings.push_back(what);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Install
Outcome Engine::Install(const InstallOptions& options, IProgressSink& sink, const std::atomic<bool>& cancel) {
    Outcome out;
    Reporter rep(sink);
    ComScope com;
    const Scope scope = options.scope;
    std::unique_ptr<Journal> journal;
    std::wstring dir, workDir;
    bool pendingSet = false;
    Existing existing;
    RestartManagerSession restart;  // programs closed because they used the app's files are restarted afterwards
    pendingReplace_.clear();
    pendingDelete_.clear();

    variant_ = pkg_.variants.empty() ? std::string() : options.variant.empty() ? pkg_.DefaultVariant() : options.variant;
    try {
        rep.Set(State::Validating, -1);
        if (!pkg_.variants.empty() && !pkg_.FindVariant(variant_)) throw Failure(ErrorCode::InvalidArguments, L"Unknown variant " + Utf8ToWide(variant_));
        log::Info(L"Install %s %s (%s scope) to '%s'", pkg_.appId.c_str(), pkg_.version.c_str(), ScopeName(scope),
                  options.installDir.c_str());
        if (pkg_.IsUninstaller()) throw Failure(ErrorCode::InvalidArguments, L"This executable is an uninstaller");
        if (!ScopeAllowed(scope)) throw Failure(ErrorCode::InvalidArguments, L"Requested scope is not allowed by the package");
        if (scope == Scope::Machine && !security::IsElevated()) {
            throw Failure(ErrorCode::ElevationRequired, L"Per-machine installation requires administrator rights");
        }
        existing = DetectExisting();
        out.upgrade = existing.product.has_value();
        if (existing.product && existing.product->scope != scope) {
            throw Failure(ErrorCode::InvalidArguments, std::wstring(L"The app is already installed for ") +
                                                           (existing.product->scope == Scope::Machine ? L"all users" : L"the current user") +
                                                           L"; uninstall it first to change the installation scope");
        }
        if (existing.blocked) {
            throw Failure(ErrorCode::DowngradeBlocked, L"Installed version " + existing.product->version + L" is newer than " + pkg_.version);
        }
        if (ForeignArpEntryExists(pkg_.appId, scope) && !(existing.foreign && existing.product->scope == scope)) {
            throw Failure(ErrorCode::RegistryError, L"Another product already uses the uninstall key '" + pkg_.appId + L"'");
        }
        RecoverPending(scope);
        std::vector<const Requirement*> installLater;  // missing prerequisites with a bundled or downloadable installer
        for (const auto& req : pkg_.ext.requirements) {
            if (!req.AppliesTo(variant_)) continue;  // e.g. a shared runtime the self-contained build does not need
            const std::wstring found = InstalledRequirementVersion(req);
            if (RequirementSatisfied(req)) {
                log::Info(L"Prerequisite %s present%s%s", req.name.c_str(), found.empty() ? L"" : L": ", found.c_str());
                continue;
            }
            log::Info(L"Prerequisite %s missing%s%s", req.name.c_str(), found.empty() ? L"" : L" (found ", found.empty() ? L"" : (found + L", too old)").c_str());
            if (!req.Installable()) {
                throw Failure(ErrorCode::PrerequisiteMissing, req.name + (req.helpUrl.empty() ? std::wstring() : L"\n" + Utf8ToWide(req.helpUrl)));
            }
            installLater.push_back(&req);
        }

        const DirCheck check = CheckInstallDir(options.installDir, scope, scope == Scope::User);
        if (check.problem != path::Problem::None) {
            const ErrorCode code = check.problem == path::Problem::Space         ? ErrorCode::DiskFull
                                   : check.problem == path::Problem::NotWritable ? ErrorCode::AccessDenied
                                                                                 : ErrorCode::UnsafePath;
            throw Failure(code, L"Install location rejected (" + Utf8ToWide(path::ProblemKey(check.problem)) + L"): " +
                                    options.installDir);
        }
        dir = check.normalized;
        out.installDir = dir;

        // Prerequisites without a bundled installer are downloaded now, before anything is changed: a network problem
        // must not leave a half-installed app. Each file is checked against the size and SHA-256 in the package.
        // Elevated, they go to a folder only administrators can change (CreateRunDirectory): nothing can be planted next
        // to an installer that runs with administrator rights. Every installer stays open from its check until it has
        // started (writes and deletion denied) and is hashed again through that handle right before it runs.
        std::map<const Requirement*, std::wstring> downloaded;
        std::wstring downloadDir;
        ScopeExit removeDownloads([&] {
            if (!downloadDir.empty()) fs::DeleteTree(downloadDir);
        });
        std::map<const Requirement*, LockedFile> locked;  // closed before removeDownloads runs
        for (const Requirement* req : installLater) {
            if (!req->installer.empty()) continue;
            if (downloadDir.empty()) {
                DWORD e = 0;
                downloadDir = security::CreateRunDirectory(L"FluentSetup-d-", e);
                if (downloadDir.empty()) throw Failure(ErrorCode::IoError, L"Cannot create a download folder", e);
            }
            // Keep the installer's own file name: some installers behave differently when renamed.
            const std::wstring dest = path::Join(downloadDir, Printf(L"%zu-", downloaded.size() + 1) +
                                                                 (req->bundled.empty() ? std::wstring(L"setup.exe") : path::FileName(req->bundled)));
            if (!req->bundled.empty()) {
                // Microsoft's installer stored in the package (redist set): decoded and verified, never installed.
                rep.Set(State::Preparing, -1, req->name);
                log::Info(L"Extracting the bundled installer of %s", req->name.c_str());
                const Sha256Digest expected = ExtractSetFile(container_, pkg_.redist, req->bundled, dest);
                LockedFile& file = locked[req] = LockFile(dest);
                if (file.digest != expected) throw Failure(ErrorCode::PackageCorrupt, L"The extracted installer changed: " + dest);
                downloaded[req] = dest;
                continue;
            }
            rep.Set(State::Downloading, 0.0, req->name);
            std::wstring error;
            log::Info(L"Downloading %s from %S", req->name.c_str(), req->downloadUrl.c_str());
            const bool ok = DownloadFile(req->downloadUrl, dest, req->hasDownloadSha256 ? &req->downloadSha256 : nullptr, req->downloadSize, cancel,
                                         [&](uint64_t done, uint64_t total) {
                                             rep.Update(total ? static_cast<double>(done) / static_cast<double>(total) : -1.0,
                                                        req->name + L" (" + FormatBytes(done) + L")");
                                         }, error);
            ThrowIfCancelled(cancel);
            if (!ok) throw Failure(ErrorCode::PrerequisiteMissing, req->name + L": " + error);
            // The checks that count are made through the locked handle: what was verified is what runs.
            LockedFile& file = locked[req] = LockFile(dest);
            if (req->hasDownloadSha256 && file.digest != req->downloadSha256) {
                throw Failure(ErrorCode::PrerequisiteMissing, req->name + L": the download changed after its SHA-256 was checked");
            }
            if (!req->downloadSigner.empty()) {
                // Vendor links that always serve the newest installer are pinned by their signature, not by a hash.
                std::wstring signer;
                if (!archive::SignedBy(dest, req->downloadSigner, &signer, file.lock.get())) {
                    throw Failure(ErrorCode::PrerequisiteMissing, req->name + L": the download is not signed by " + req->downloadSigner +
                                                                  (signer.empty() ? std::wstring(L" (no trusted signature)") : L" (signed by " + signer + L")"));
                }
            }
            downloaded[req] = dest;
        }

        std::optional<InstallRecord> oldRecord;
        if (existing.foreign) {
            log::Info(L"Adopting the existing installation of %s %s in %s (installed by another installer)", pkg_.appId.c_str(),
                      existing.product->version.c_str(), existing.product->installDir.c_str());
        } else if (existing.product) {
            try {
                oldRecord = LoadVerifiedRecord(*existing.product);
            } catch (const Failure& f) {
                log::Warn(L"Previous install record unusable, files of the old version may remain: %s", f.detail().c_str());
            }
        }
        const std::map<std::string, std::wstring> inputs = EffectiveInputs(options, oldRecord ? &*oldRecord : nullptr);
        const std::wstring mainExe = pkg_.mainExecutable.empty() ? std::wstring() : path::Join(dir, pkg_.mainExecutable);
        const PlaceholderContext ctx{dir, mainExe, pkg_.version, pkg_.appId, &inputs};
        const bool machineAdmin = scope == Scope::Machine && security::IsElevated();
        ThrowIfCancelled(cancel);

        // ---- Preparing --------------------------------------------------------------------------------------
        rep.Set(State::Preparing, -1);
        if (existing.product) RunCloseCommand(existing.product->installDir);
        for (const auto& still : CloseProcesses(pkg_.ext.closeProcesses)) log::Warn(L"%s could not be closed", still.c_str());
        // install.legacyMsi: after every check that can stop the install and before anything of it is written. Removed
        // later, Windows Installer would delete the files this install has just put into the same folder; only
        // overwritten, its registration would restore its own files (self-repair). The rollback cannot bring it back.
        ThrowIfCancelled(cancel);
        RemoveLegacyMsiProducts(pkg_.ext, rep, out);
        if (existing.product && security::IsElevated()) {
            // The previous build's native images no longer match the assemblies about to be replaced.
            for (const auto& a : pkg_.ext.ngen) RunNGen(path::Join(dir, a), false);
        }
        SetPending(pkg_.appId, scope, dir);
        pendingSet = true;
        std::vector<std::wstring> created;
        const bool preexistingEmpty = fs::IsDirectory(dir) && fs::IsDirectoryEmpty(dir);
        // Outside Program Files a folder inherits whatever its parent allows (often write access for all users), which
        // would let a standard user replace binaries that admins and elevated actions run. Folders we create get the
        // protected security as they are created (owner Administrators, nothing inherited), so nothing can be planted
        // in between; an empty folder the user picked gets it before anything is written. A folder that already holds
        // files keeps its permissions (the app may rely on writing into it: upgrades of apps installed by other
        // installers); a fresh install only goes there when administrators alone control it (CheckInstallDir).
        const bool protect = scope == Scope::Machine && !path::IsSameOrUnder(dir, path::KnownFolder(FOLDERID_ProgramFiles));
        security::MachineInstallSecurity machineSecurity;
        if (protect && !machineSecurity.get()) throw Failure(ErrorCode::Internal, L"Cannot build the security descriptor of the install folder");
        fs::CreateDirectories(dir, &created, protect ? machineSecurity.get() : nullptr);
        if (protect && created.empty()) {
            if (preexistingEmpty) {
                if (const DWORD e = security::ApplyMachineInstallAcl(dir); e != 0) {
                    throw Failure(ErrorCode::UnsafePath, L"Cannot protect the install folder " + dir + L" from changes by other users", e);
                }
            } else if (!security::IsAdministratorControlled(dir)) {
                log::Warn(L"Per-machine install into the existing folder %s keeps that folder's permissions (other users can change it)", dir.c_str());
            }
        }
        {
            UniqueHandle dh(::CreateFileW(path::Long(dir).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
            if (!dh || !EqualsIgnoreCase(fs::FinalPath(dh.get()), dir)) {
                throw Failure(ErrorCode::UnsafePath, L"Install directory resolves to a different location: " + dir);
            }
        }
        workDir = path::Join(dir, kWorkDirName);
        if (fs::Exists(workDir)) {
            if (fs::IsLinkLike(workDir)) throw Failure(ErrorCode::UnsafePath, L"Work directory is a link");
            fs::DeleteTree(workDir);
        }
        fs::CreateDirectories(workDir);
        ::SetFileAttributesW(path::Long(workDir).c_str(), FILE_ATTRIBUTE_HIDDEN);
        journal = std::make_unique<Journal>(path::Join(workDir, L"journal.jsonl"));
        journal->Begin(L"install", dir, scope, pkg_.appId);
        for (const auto& d : created) journal->Mkdir(d);
        const std::wstring backup = path::Join(workDir, L"b-" + RandomToken().substr(0, 10));
        fs::CreateDirectories(backup);

        std::vector<std::wstring> wasRunning;  // services that ran before this update
        if (existing.product) {
            // The app's services are stopped before their files are replaced (a rollback starts them again).
            std::vector<std::wstring> services;
            for (const auto& s : pkg_.ext.services) services.push_back(s.name);
            if (oldRecord) services.insert(services.end(), oldRecord->services.begin(), oldRecord->services.end());
            for (const auto& name : services) {
                if (!machineAdmin || !ServiceRunning(name) ||
                    std::any_of(wasRunning.begin(), wasRunning.end(), [&](const std::wstring& n) { return EqualsIgnoreCase(n, name); })) {
                    continue;
                }
                journal->ServiceStopped(name);
                wasRunning.push_back(name);
                if (!StopServiceByName(name, 30000)) log::Warn(L"Service %s could not be stopped", name.c_str());
            }
            // Other programs that use files about to be replaced (Explorer extensions, editors, the app itself).
            if (pkg_.ext.restartManager) {
                // Existence is checked for the few files that get registered (RegisterWithRestartManager).
                std::vector<std::wstring> files;
                std::unordered_set<std::wstring> seen;
                const auto addFile = [&](const std::wstring& rel) {
                    const std::wstring f = path::Join(dir, rel);
                    if (seen.insert(ToLower(f)).second) files.push_back(f);
                };
                for (const auto& f : pkg_.payload.files) {
                    if (Selected(f)) addFile(f.path);
                }
                if (oldRecord) {
                    for (const auto& f : oldRecord->files) addFile(f.path);
                }
                addFile(kUninstallerName);
                if (restart.Start(dir, files)) {
                    for (const auto& name : restart.Shutdown()) log::Warn(L"%s still uses the app's files", name.c_str());
                }
            }
        }

        // ---- Installing (decode + verify + place, journaled) ------------------------------------------------
        rep.Set(State::Installing, 0.02);
        std::vector<RecordFile> recordFiles;
        InstallPayload(dir, backup, *journal, rep, cancel, recordFiles, oldRecord ? &*oldRecord : nullptr);
        std::unordered_set<std::wstring> newSet;
        for (const auto& f : pkg_.payload.files) {
            if (Selected(f)) newSet.insert(ToLower(f.path));  // switching variants removes the other build's files
        }
        for (const auto& d : pkg_.payload.directories) {
            std::vector<std::wstring> made;
            fs::CreateDirectories(path::Join(dir, d), &made);
            for (const auto& p : made) journal->Mkdir(p);
        }
        // Files of the previous version that this version no longer ships.
        if (oldRecord) {
            for (const auto& f : oldRecord->files) {
                if (newSet.count(ToLower(f.path))) continue;
                const std::wstring target = path::Join(dir, f.path);
                if (f.preserve) {
                    if (fs::Exists(target)) recordFiles.push_back(f);
                    continue;
                }
                if (!fs::Exists(target) || fs::IsLinkLike(target) || fs::IsDirectory(target)) continue;
                const std::wstring saved = path::Join(backup, f.path);
                fs::CreateDirectories(path::Parent(saved));
                journal->Backup(target, saved);
                if (const DWORD e = fs::Move(target, saved)) {
                    if (!InUse(e) || !pkg_.ext.rebootForLockedFiles || !security::IsElevated()) ThrowMove(e, L"Cannot remove obsolete file " + target);
                    pendingDelete_.push_back(target);
                }
            }
        }
        // Files of the variants not chosen that no install record lists: left by an adopted Inno/NSIS install, or by an
        // install whose record predates them. They are the package's own files, so they go like those the record lists.
        // Without this, an Inno-installed self-contained .NET build updated to the framework-dependent variant keeps its
        // hostfxr.dll / coreclr.dll, and the apphost then runs app-local and finds no framework (0x80008096).
        if (!pkg_.variants.empty()) {
            std::unordered_set<std::wstring> swept;
            for (const auto& f : pkg_.payload.files) {
                if (Selected(f) || f.preserve) continue;
                const std::wstring key = ToLower(f.path);
                if (newSet.count(key) || !swept.insert(key).second) continue;
                const std::wstring target = path::Join(dir, f.path);
                if (!fs::Exists(target) || fs::IsLinkLike(target) || fs::IsDirectory(target) || fs::HasLinkInPath(path::Parent(target))) continue;
                const std::wstring saved = path::Join(backup, L"~variant\\" + f.path);
                fs::CreateDirectories(path::Parent(saved));
                journal->Backup(target, saved);
                const DWORD attrs = fs::Attributes(target);
                if (attrs & FILE_ATTRIBUTE_READONLY) ::SetFileAttributesW(path::Long(target).c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
                if (const DWORD e = fs::Move(target, saved)) {
                    if (!InUse(e) || !pkg_.ext.rebootForLockedFiles || !security::IsElevated()) ThrowMove(e, L"Cannot remove obsolete file " + target);
                    pendingDelete_.push_back(target);
                }
                log::Info(L"Removed unrecorded file of variant %S: %s", f.variant.c_str(), f.path.c_str());
            }
        }
        // install.cleanup.removeFiles: leftovers no install record knows about, e.g. the uninstaller of the Inno Setup
        // or NSIS installation this one adopted ("unins000.exe"). Journaled like any other change, so a rollback puts
        // them back.
        for (const auto& pattern : pkg_.ext.installCleanup.removeFiles) {
            for (const auto& target : MatchFiles(dir, pattern)) {
                const std::wstring rel = target.substr(dir.size() + 1);
                if (newSet.count(ToLower(rel)) || EqualsIgnoreCase(rel, kUninstallerName) || EqualsIgnoreCase(rel, kRecordName)) continue;
                const std::wstring saved = path::Join(backup, L"~removed\\" + rel);
                fs::CreateDirectories(path::Parent(saved));
                journal->Backup(target, saved);
                const DWORD attrs = fs::Attributes(target);
                if (attrs & FILE_ATTRIBUTE_READONLY) ::SetFileAttributesW(path::Long(target).c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
                if (const DWORD e = fs::Move(target, saved)) ThrowMove(e, L"Cannot remove " + target);
                log::Info(L"Removed leftover %s", rel.c_str());
            }
        }
        ThrowIfCancelled(cancel);

        // ---- Registering ------------------------------------------------------------------------------------
        rep.Set(State::Registering, 0.96, {}, false);
        journal->Flush();
        const auto replaceInDir = [&](const std::wstring& target) {
            if (!fs::Exists(target)) return;
            const std::wstring saved = path::Join(backup, path::FileName(target));
            journal->Backup(target, saved);
            if (const DWORD e = fs::Move(target, saved)) ThrowMove(e, L"Cannot replace " + target);
        };
        const std::wstring uninstaller = path::Join(dir, kUninstallerName);
        const std::wstring uninstallerNew = path::Join(workDir, L"uninstall.new");
        WriteUninstaller(uninstallerNew);
        replaceInDir(uninstaller);
        journal->Place(uninstaller);
        if (const DWORD e = fs::Move(uninstallerNew, uninstaller)) ThrowMove(e, L"Cannot place the uninstaller");

        // Shortcuts: the app's own (offers) and shortcuts[]; those of the previous version that are no longer wanted go.
        out.mainExecutable = mainExe;
        const auto wantShortcut = [&](Offer offer, bool chosen) { return offer == Offer::On || (OfferVisible(offer) && chosen); };
        const auto plans = PlanShortcuts(dir, scope, wantShortcut(pkg_.startMenuShortcut, options.startMenuShortcut),
                                         wantShortcut(pkg_.desktopShortcut, options.desktopShortcut), options.choices, ctx);
        std::vector<std::wstring> shortcuts;
        int linkIndex = 0;
        for (const auto& plan : plans) {
            const std::wstring& link = plan.link;
            std::wstring saved;
            if (fs::Exists(link)) {
                saved = path::Join(backup, L"link" + std::to_wstring(linkIndex++) + L".lnk");
                journal->Shortcut(link, saved);
                fs::Move(link, saved);
            } else {
                journal->Shortcut(link, L"");
            }
            if (!fs::IsDirectory(path::Parent(link))) fs::CreateDirectories(path::Parent(link));  // a Start menu folder
            CreateShortcut(link, plan.spec);
            shortcuts.push_back(link);
        }
        if (oldRecord) {
            for (const auto& old : oldRecord->shortcuts) {
                const bool kept = std::any_of(shortcuts.begin(), shortcuts.end(), [&](const std::wstring& d) { return EqualsIgnoreCase(d, old); });
                if (kept || !fs::Exists(old)) continue;
                const std::wstring saved = path::Join(backup, L"link" + std::to_wstring(linkIndex++) + L".lnk");
                journal->Backup(old, saved);
                fs::Move(old, saved);
            }
        }

        // Registry: file types, URL schemes, App Paths and the package's registry values (journaled); what the previous
        // version wrote and this one no longer does is removed.
        RegistryWriter writer(RootFor(scope), journal.get());
        const RegistrationContext rctx{&pkg_, dir, scope, &options.choices, ctx};
        const std::vector<RegistryItem> registry = ApplyRegistration(rctx, writer);
        if (oldRecord) {
            std::vector<RegistryItem> obsolete;
            for (const auto& old : oldRecord->registry) {
                if (!StillWritten(old, registry)) obsolete.push_back(old);
            }
            RemoveRegistryItems(obsolete, writer);
        }
        // Config files in the install folder (journaled; edited payload files are recorded with their new hash).
        WriteConfigFiles(true, dir, options.choices, ctx, journal.get(), backup, &recordFiles, out);

        // Install record.
        InstallRecord record;
        record.appId = pkg_.appId;
        record.name = pkg_.name;
        record.version = pkg_.version;
        record.publisher = pkg_.publisher;
        record.mainExecutable = pkg_.mainExecutable;
        record.scope = scope;
        record.installDir = dir;
        record.files = recordFiles;
        std::vector<std::wstring> relFiles;
        for (const auto& f : recordFiles) relFiles.push_back(f.path);
        record.directories = ImpliedDirectories(relFiles, pkg_.payload.directories);
        record.shortcuts = shortcuts;
        record.choices = options.choices;
        record.inputs = Remembered(pkg_, inputs);
        record.sourcePackage = path::ModulePath();
        record.sourcePackageSha256 = container_.HeaderDigestHex();
        // The whole file, read through the container's handle (writes and deletion denied while setup runs): a repair
        // runs this file again, possibly with administrator rights, so the code in front of the package counts too.
        const Sha256Digest setupDigest = container_.FileDigest();
        record.sourcePackageFileSha256 = Utf8ToWide(ToHex(setupDigest));
        if (!options.sourcePackage.empty() && !EqualsIgnoreCase(options.sourcePackage, record.sourcePackage)) {
            // An elevated repair runs a private copy of the original Setup.exe; the original stays the one to record,
            // if it is still exactly this file.
            try {
                if (LockFile(options.sourcePackage).digest == setupDigest) record.sourcePackage = options.sourcePackage;
                else log::Warn(L"%s differs from the running setup; recording the running file", options.sourcePackage.c_str());
            } catch (const Failure& f) {
                log::Warn(L"Not recording %s as this version's setup: %s", options.sourcePackage.c_str(), f.detail().c_str());
            }
        }
        record.updateChannel = !options.updateChannel.empty() ? options.updateChannel : oldRecord ? oldRecord->updateChannel : std::wstring();
        if (!record.updateChannel.empty()) log::Info(L"Update channel: %s", record.updateChannel.c_str());
        // The language the user installed in (picker or /lang): uninstall.exe and /modify open in it.
        record.uiLanguage = IsLanguageTagName(options.language) ? options.language : oldRecord ? oldRecord->uiLanguage : std::wstring();
        record.registry = registry;
        record.environment = PlannedEnvironment(pkg_, options.choices, ctx);
        const std::vector<FirewallRule> firewall = machineAdmin ? PlannedFirewall(pkg_, dir, options.choices) : std::vector<FirewallRule>();
        if (machineAdmin) {
            for (const auto& svc : pkg_.ext.services) record.services.push_back(svc.name);
            record.firewall = !firewall.empty();
        }
        record.createdRoot = std::any_of(created.begin(), created.end(), [&](const std::wstring& c) { return EqualsIgnoreCase(c, dir); }) ||
                             (oldRecord && oldRecord->createdRoot);
        const std::string recordJson = json::Serialize(RecordToJson(record), 2);
        const std::wstring recordPath = path::Join(dir, kRecordName);
        replaceInDir(recordPath);
        journal->Place(recordPath);
        fs::WriteAllAtomic(recordPath, {reinterpret_cast<const uint8_t*>(recordJson.data()), recordJson.size()});

        // Apps & features entry.
        journal->Registry(SnapshotArp(pkg_.appId, scope));
        ArpEntry arp;
        arp.displayName = pkg_.name;
        arp.displayVersion = pkg_.version;
        arp.publisher = pkg_.publisher;
        arp.displayIcon = (mainExe.empty() ? uninstaller : mainExe) + L",0";
        arp.installLocation = dir;
        arp.uninstallString = L"\"" + uninstaller + L"\" /uninstall";
        arp.quietUninstallString = L"\"" + uninstaller + L"\" /uninstall /quiet";
        arp.modifyPath = L"\"" + uninstaller + L"\" /modify";
        arp.urlInfoAbout = pkg_.website;
        arp.helpLink = pkg_.supportUrl;
        arp.urlUpdateInfo = pkg_.releaseNotesUrl;
        arp.comments = pkg_.description;
        arp.variant = Utf8ToWide(variant_);
        arp.variantChosen = options.variantChosen && !variant_.empty();
        arp.language = record.uiLanguage;
        arp.recordSha256 = Utf8ToWide(ToHex(Sha256::Of({reinterpret_cast<const uint8_t*>(recordJson.data()), recordJson.size()})));
        uint64_t installedBytes = 0;
        for (const auto& f : pkg_.payload.files) installedBytes += Selected(f) ? f.size : 0;
        arp.estimatedSizeKb = static_cast<uint32_t>(std::min<uint64_t>((installedBytes + 1023) / 1024, 0xFFFFFFFFu));
        Version v;
        Version::Parse(pkg_.version, v);
        arp.versionMajor = v.Major();
        arp.versionMinor = v.Minor();
        WriteArp(pkg_.appId, scope, arp);

        // Bundled prerequisite installers, then the package's own post-install steps (payload executables only).
        if (!installLater.empty()) rep.Set(State::InstallingPrerequisites, -1, {}, false);
        for (const Requirement* req : installLater) {
            const std::wstring exe = !req->installer.empty() ? path::Join(dir, req->installer) : downloaded[req];
            if (!req->installer.empty() && (!path::IsStrictlyUnder(exe, dir) || fs::HasLinkInPath(path::Parent(exe)))) {
                throw Failure(ErrorCode::UnsafePath, L"Prerequisite installer is not a file inside the install directory: " + req->installer);
            }
            rep.Update(-1, req->name);
            log::Info(L"Installing prerequisite %s from %s", req->name.c_str(), exe.c_str());
            if (const auto it = locked.find(req); it != locked.end() && fs::HashFile(it->second.lock.get()) != it->second.digest) {
                throw Failure(ErrorCode::PackageCorrupt, req->name + L": the installer changed after it was verified: " + exe);
            }
            const ActionResult r = RunProgram(exe, req->installerArgs, 1800);
            locked.erase(req);  // it has run; the folder can go
            if (!r.ok || !RequirementSatisfied(*req)) {
                const std::wstring found = InstalledRequirementVersion(*req);
                const std::wstring why = req->name + (found.empty() ? std::wstring() : L" " + found + L" < " + req->minVersionText) + L": " +
                                         (r.ok ? Printf(L"installer exit code %lld", static_cast<long long>(r.exitCode)) : r.detail);
                // A required minimum the app cannot run without: undo the installation rather than leave a broken app.
                if (req->mustSucceed) {
                    throw Failure(ErrorCode::PrerequisiteMissing, why + (req->helpUrl.empty() ? std::wstring() : L"\n" + Utf8ToWide(req->helpUrl)));
                }
                out.warnings.push_back(why);  // the app's files are in place; the user can install the runtime later
            }
        }
        // Leftovers of earlier versions that would otherwise run alongside this one (tasks, Run values, shortcuts),
        // removed before the actions so an action can register its own replacement. Not undone by a rollback.
        const Cleanup& ic = pkg_.ext.installCleanup;
        for (const auto& t : ic.removeScheduledTasks) DeleteScheduledTask(t);  // logs what it removed
        for (const auto& r : ic.removeRunValues) DeleteRunValue(r);
        for (const auto& s : ic.removeShortcuts) DeleteShortcutsNamed(s);
        // "Start with Windows"-style options: a Run value for the main executable while the option is selected.
        for (const auto& opt : pkg_.ext.options) {
            if (opt.startupName.empty() || pkg_.mainExecutable.empty()) continue;
            const auto it = options.choices.find(opt.id);
            if (opt.required || (it != options.choices.end() ? it->second : opt.defaultValue)) {
                if (!WriteRunValue(opt.startupName, path::Join(dir, pkg_.mainExecutable), opt.startupArgs)) out.warnings.push_back(L"Could not register " + opt.startupName);
            } else {
                DeleteRunValue(opt.startupName);
            }
        }
        if (security::IsElevated()) {
            for (const auto& a : pkg_.ext.ngen) RunNGen(path::Join(dir, a), true);  // queued: compiled when the PC is idle
        }
        RunActions(Action::When::AfterInstall, dir, options.choices, out, nullptr, &ctx);

        // ---- Finalizing: point of no return -----------------------------------------------------------------
        rep.Set(State::Finalizing, 0.99, {}, false);
        journal->Commit();
        // Command-line tools: folders on PATH (after the commit, so a rollback never leaves PATH changed).
        for (const auto& rel : pkg_.ext.addToPath) {
            if (!AddToPath(rel.empty() ? dir : path::Join(dir, rel), scope == Scope::Machine)) out.warnings.push_back(L"Could not add the app to PATH");
        }
        // Uninstall entries of older product names now point at files this install replaced.
        for (const auto& k : ic.removeUninstallKeys) {
            if (!EqualsIgnoreCase(k, pkg_.appId) && DeleteForeignArpEntry(k, scope)) log::Info(L"Removed uninstall entry %s", k.c_str());
        }
        for (const auto& k : pkg_.ext.legacyUninstallKeys) {
            if (!EqualsIgnoreCase(k, pkg_.appId) && DeleteForeignArpEntry(k, scope)) log::Info(L"Removed legacy uninstall entry %s", k.c_str());
        }
        if (oldRecord) {
            std::vector<std::wstring> oldFiles;
            for (const auto& f : oldRecord->files) oldFiles.push_back(f.path);
            RemoveEmptyDirectories(dir, ImpliedDirectories(oldFiles, oldRecord->directories));
            for (const auto& old : oldRecord->shortcuts) RemoveEmptyShortcutFolder(old, scope);  // startMenuFolder changed
        }
        // After the commit (like PATH): environment variables, services, firewall rules, config files in app data
        // folders, files in use that are replaced at the next restart. Failures here are warnings.
        ApplyEnvironment(rctx, oldRecord ? oldRecord->environment : std::vector<EnvironmentItem>(), out.warnings);
        if (machineAdmin) {
            for (const auto& svc : pkg_.ext.services) {
                std::wstring error;
                if (!InstallService(svc, path::Join(dir, svc.run), error)) {
                    out.warnings.push_back(error);
                    continue;
                }
                const bool ranBefore = std::any_of(wasRunning.begin(), wasRunning.end(), [&](const std::wstring& n) { return EqualsIgnoreCase(n, svc.name); });
                if ((svc.start || ranBefore) && svc.startType != SERVICE_DISABLED && !StartServiceByName(svc.name, &error)) {
                    out.warnings.push_back(L"Service " + svc.name + L" did not start: " + error);
                }
            }
            if (oldRecord) {
                for (const auto& name : oldRecord->services) {
                    const bool kept = std::any_of(pkg_.ext.services.begin(), pkg_.ext.services.end(), [&](const ServiceDef& d) { return EqualsIgnoreCase(d.name, name); });
                    if (!kept) DeleteServiceByName(name);
                }
            }
            if (!firewall.empty() || (oldRecord && oldRecord->firewall)) {
                std::wstring error;
                if (!ReplaceFirewallRules(L"FluentSetup:" + pkg_.appId, firewall, error)) out.warnings.push_back(error);
            }
        }
        WriteConfigFiles(false, dir, options.choices, ctx, nullptr, {}, nullptr, out);
        if (!registry.empty() || (oldRecord && !oldRecord->registry.empty())) NotifyAssociationsChanged();
        ScheduleRebootOperations(pendingReplace_, pendingDelete_, dir, out);
        restart.Restart();
        journal.reset();
        if (!fs::DeleteTree(workDir)) log::Warn(L"Could not fully remove %s", workDir.c_str());
        ClearPending(pkg_.appId, scope);
        ::SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, dir.c_str(), nullptr);

        rep.Set(State::Completed, 1.0, {}, false);
        log::Info(L"Install completed: %zu files%s%S", recordFiles.size(), variant_.empty() ? L"" : L", variant ", variant_.c_str());
        return out;
    } catch (const Failure& f) {
        out.code = f.code();
        out.detail = Describe(f);
    } catch (const std::exception&) {
        out.code = ErrorCode::Internal;
        out.detail = L"Unexpected exception";
    }

    // ---- failure / cancel path ----------------------------------------------------------------------------------
    log::Error(L"Install failed: %s [%s]", out.detail.c_str(), ErrorCodeName(out.code));
    if (journal) {
        rep.Set(State::RollingBack, -1, {}, false);
        const auto entries = journal->Entries();
        journal.reset();
        if (!JournalCommitted(entries)) {
            const auto stats = Rollback(entries, dir, scope, pkg_.appId);
            log::Info(L"Rollback: %u undone, %u failed", stats.undone, stats.failed);
            out.rolledBack = stats.failed == 0;
            if (stats.failed == 0) fs::DeleteTree(workDir);
            else RewriteJournal(path::Join(workDir, L"journal.jsonl"), stats.remaining);
            if (fs::IsDirectory(dir) && fs::IsDirectoryEmpty(dir)) ::RemoveDirectoryW(path::Long(dir).c_str());
        }
    } else {
        out.rolledBack = true;  // nothing was changed yet
    }
    if (pendingSet && out.rolledBack) ClearPending(pkg_.appId, scope);
    restart.Restart();  // the previous version is back in place
    rep.Set(State::Failed, -1, {}, false);
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Uninstall

Outcome Engine::Uninstall(const std::wstring& originDir, IProgressSink& sink, const std::atomic<bool>& cancel, bool removeUserData) {
    Outcome out;
    Reporter rep(sink);
    ComScope com;
    std::unique_ptr<Journal> journal;
    std::wstring dir, workDir;
    Scope scope = Scope::User;
    bool pendingSet = false;
    RestartManagerSession restart;
    pendingReplace_.clear();
    pendingDelete_.clear();

    try {
        rep.Set(State::Validating, -1);
        std::optional<InstalledProduct> product;
        for (const Scope s : {Scope::User, Scope::Machine}) {
            auto p = QueryInstalled(pkg_.appId, s);
            if (p && (originDir.empty() || EqualsIgnoreCase(p->installDir, originDir))) {
                product = p;
                break;
            }
        }
        if (!product) throw Failure(ErrorCode::NotInstalled, L"No matching installation of " + pkg_.appId + L" was found");
        scope = product->scope;
        out.upgrade = true;  // "restored" wording on rollback
        log::Info(L"Uninstall %s %s (%s scope) from '%s'", pkg_.appId.c_str(), product->version.c_str(), ScopeName(scope),
                  product->installDir.c_str());
        if (scope == Scope::Machine && !security::IsElevated()) {
            throw Failure(ErrorCode::ElevationRequired, L"Removing a per-machine installation requires administrator rights");
        }
        RecoverPending(scope);
        const InstallRecord record = LoadVerifiedRecord(*product);
        dir = record.installDir;
        out.installDir = dir;
        if (fs::HasLinkInPath(dir)) throw Failure(ErrorCode::UnsafePath, L"Install directory goes through a link");
        ThrowIfCancelled(cancel);

        rep.Set(State::Preparing, -1);
        SetPending(pkg_.appId, scope, dir);
        pendingSet = true;
        workDir = path::Join(dir, kWorkDirName);
        if (fs::Exists(workDir)) {
            if (fs::IsLinkLike(workDir)) throw Failure(ErrorCode::UnsafePath, L"Work directory is a link");
            fs::DeleteTree(workDir);
        }
        fs::CreateDirectories(workDir);
        ::SetFileAttributesW(path::Long(workDir).c_str(), FILE_ATTRIBUTE_HIDDEN);
        journal = std::make_unique<Journal>(path::Join(workDir, L"journal.jsonl"));
        journal->Begin(L"uninstall", dir, scope, pkg_.appId);
        const std::wstring trash = path::Join(workDir, L"t-" + RandomToken().substr(0, 10));
        fs::CreateDirectories(trash);

        RunCloseCommand(dir);
        for (const auto& still : CloseProcesses(pkg_.ext.closeProcesses)) log::Warn(L"%s could not be closed", still.c_str());
        const std::wstring mainExe = record.mainExecutable.empty() ? std::wstring() : path::Join(dir, record.mainExecutable);
        const PlaceholderContext ctx{dir, mainExe, record.version, pkg_.appId, &record.inputs};
        RunActions(Action::When::BeforeUninstall, dir, record.choices, out, nullptr, &ctx);
        if (security::IsElevated()) {
            for (const auto& a : pkg_.ext.ngen) RunNGen(path::Join(dir, a), false);  // drop native images before the files go
        }
        const bool machineAdmin = scope == Scope::Machine && security::IsElevated();
        for (const auto& name : record.services) {
            if (!machineAdmin || !ServiceRunning(name)) continue;
            journal->ServiceStopped(name);
            if (!StopServiceByName(name, 30000)) log::Warn(L"Service %s could not be stopped", name.c_str());
        }
        if (pkg_.ext.restartManager) {
            // Programs that hold the app's files open (not uninstall.exe: the original uninstaller still waits on it).
            std::vector<std::wstring> files;
            for (const auto& f : record.files) {
                if (!f.preserve) files.push_back(path::Join(dir, f.path));
            }
            if (restart.Start(dir, files, path::Join(dir, kUninstallerName))) {
                for (const auto& name : restart.Shutdown()) log::Warn(L"%s still uses the app's files", name.c_str());
            }
        }
        rep.Set(State::Removing, 0.0);
        {
            // The installed files move to the trash folder (journaled first, so a failure puts them all back), from
            // several threads: each move costs the file system's per-file latency, not CPU.
            struct Removal {
                const RecordFile* file;
                std::wstring target, saved;
                DWORD attrs = INVALID_FILE_ATTRIBUTES;
                DWORD error = 0;
                bool skip = false;  // not a regular file inside the install directory
            };
            std::vector<Removal> removals;
            std::vector<const std::wstring*> rels;
            std::unordered_set<std::wstring> owned, known;
            std::vector<std::wstring> allFiles;
            for (const auto& f : record.files) {
                allFiles.push_back(f.path);
                if (f.preserve) continue;
                owned.insert(ToLower(f.path));
                removals.push_back({&f, path::Join(dir, f.path), path::Join(trash, f.path)});
                rels.push_back(&f.path);
            }
            // Folders that hold nothing but the app's own files go with one rename each; whatever remains (files next
            // to user data, in folders a program holds open, at the top level) is moved file by file below.
            for (const auto& d : ImpliedDirectories(allFiles, record.directories)) known.insert(ToLower(d));
            MoveOwnedSubtrees(dir, trash, owned, known, *journal);
            const auto levels = ParentDirsByDepth(rels);
            const auto safeDirs = SafeDirectories(dir, levels);
            const unsigned threads = removals.size() >= 16 ? IoThreads() : 1;
            ParallelFor(removals.size(), [&](size_t k) {
                Removal& r = removals[k];
                r.attrs = fs::Attributes(r.target);
                if (r.attrs == INVALID_FILE_ATTRIBUTES) return;
                const size_t cut = r.file->path.rfind(L'\\');
                r.skip = (r.attrs & FILE_ATTRIBUTE_DIRECTORY) || fs::IsLinkLike(r.target) ||
                         (cut != std::wstring::npos && !safeDirs.count(ToLower(r.file->path.substr(0, cut))));
            }, threads);
            std::vector<size_t> moving;
            std::vector<const std::wstring*> movingRels;
            for (size_t k = 0; k < removals.size(); ++k) {
                const Removal& r = removals[k];
                if (r.attrs == INVALID_FILE_ATTRIBUTES) continue;
                if (r.skip) {
                    log::Warn(L"Skipping %s: not a regular file inside the install directory", r.target.c_str());
                    continue;
                }
                moving.push_back(k);
                movingRels.push_back(&r.file->path);
            }
            CreateDirectoryTree(trash, ParentDirsByDepth(movingRels), nullptr);
            for (const size_t k : moving) journal->Backup(removals[k].target, removals[k].saved);
            journal->Flush();
            const auto caller = std::this_thread::get_id();
            std::atomic<size_t> moved{0};
            ParallelFor(moving.size(), [&](size_t m) {
                ThrowIfCancelled(cancel);
                Removal& r = removals[moving[m]];
                if (r.attrs & FILE_ATTRIBUTE_READONLY) ::SetFileAttributesW(path::Long(r.target).c_str(), r.attrs & ~FILE_ATTRIBUTE_READONLY);
                r.error = fs::Move(r.target, r.saved);
                const size_t n = ++moved;
                if (std::this_thread::get_id() == caller) {  // the reporter belongs to this thread
                    rep.Update(0.9 * static_cast<double>(n) / static_cast<double>(moving.size()), r.file->path);
                }
            }, threads);
            for (const size_t k : moving) {
                const Removal& r = removals[k];
                if (r.error == 0) continue;
                if (!InUse(r.error) || !pkg_.ext.rebootForLockedFiles || !security::IsElevated()) ThrowMove(r.error, L"Cannot remove " + r.target);
                pendingDelete_.push_back(r.target);  // deleted at the next restart
            }
        }
        int linkIndex = 0;
        for (const auto& link : record.shortcuts) {
            if (!fs::Exists(link)) continue;
            const std::wstring saved = path::Join(trash, L"link" + std::to_wstring(linkIndex++) + L".lnk");
            journal->Backup(link, saved);
            fs::Move(link, saved);
        }
        const std::wstring recordPath = path::Join(dir, kRecordName);
        journal->Backup(recordPath, path::Join(trash, kRecordName));
        if (const DWORD e = fs::Move(recordPath, path::Join(trash, kRecordName))) ThrowMove(e, L"Cannot remove the install record");
        ThrowIfCancelled(cancel);

        rep.Set(State::Registering, 0.95, {}, false);
        {
            // File types, URL schemes, App Paths and registry values the installation wrote (journaled).
            RegistryWriter writer(RootFor(scope), journal.get());
            RemoveRegistryItems(record.registry, writer);
        }
        journal->Registry(SnapshotArp(pkg_.appId, scope));
        DeleteArp(pkg_.appId, scope);

        rep.Set(State::Finalizing, 0.98, {}, false);
        journal->Commit();
        journal.reset();
        // Declared cleanup of things the app itself created (scheduled tasks, Run values, caches under AppData).
        for (const auto& t : pkg_.ext.cleanup.removeScheduledTasks) DeleteScheduledTask(t);  // logs what it removed
        for (const auto& v : pkg_.ext.cleanup.removeRunValues) DeleteRunValue(v);
        for (const auto& opt : pkg_.ext.options) {
            if (!opt.startupName.empty()) DeleteRunValue(opt.startupName);
        }
        for (const auto& s : pkg_.ext.cleanup.removeShortcuts) DeleteShortcutsNamed(s);
        for (const auto& link : record.shortcuts) RemoveEmptyShortcutFolder(link, scope);  // install.startMenuFolder
        for (const auto& k : pkg_.ext.cleanup.removeRegistryKeys) DeleteRegistryKey(k);
        // An unpackaged app registers the display name and icon of its AppUserModelID itself
        // (HKCU\Software\Classes\AppUserModelId\<id>); the IDs the package declares are the app's own.
        std::vector<std::wstring> aumids;
        if (!pkg_.ext.appUserModelId.empty()) aumids.push_back(pkg_.ext.appUserModelId);
        for (const auto& s : pkg_.ext.shortcuts) {
            if (!s.appUserModelId.empty()) aumids.push_back(s.appUserModelId);
        }
        for (const auto& id : aumids) {
            if (::RegDeleteTreeW(HKEY_CURRENT_USER, (L"Software\\Classes\\AppUserModelId\\" + id).c_str()) == ERROR_SUCCESS)
                log::Info(L"Removed the AppUserModelID registration %s", id.c_str());
        }
        for (const auto& rel : pkg_.ext.addToPath) RemoveFromPath(rel.empty() ? dir : path::Join(dir, rel), scope == Scope::Machine);
        RemoveEnvironment(record.environment, scope == Scope::Machine);
        if (machineAdmin) {
            for (const auto& name : record.services) DeleteServiceByName(name);
            if (record.firewall) RemoveFirewallRules(L"FluentSetup:" + pkg_.appId);
        }
        if (!record.registry.empty()) NotifyAssociationsChanged();
        // Elevated leftovers first: their markers may live in the user data removed next.
        if (security::IsElevated() && ElevatedCleanupApplies()) RunElevatedCleanup(out);
        if (removeUserData) {
            for (const auto& tpl : pkg_.ext.userData.paths) RemoveDataPath(tpl, dir);
        }
        for (const auto& tpl : pkg_.ext.cleanup.removeData) RemoveDataPath(tpl, dir);  // folders or single files
        std::vector<std::wstring> relFiles;
        for (const auto& f : record.files) relFiles.push_back(f.path);
        RemoveEmptyDirectories(dir, ImpliedDirectories(relFiles, record.directories));
        if (!fs::DeleteTree(workDir)) log::Warn(L"Could not fully remove %s", workDir.c_str());
        const std::wstring uninstaller = path::Join(dir, kUninstallerName);
        if (fs::Exists(uninstaller) && fs::DeleteFileForce(uninstaller) != 0) {
            out.deferredDeletes.push_back(uninstaller);  // still running: removed after it exits
        }
        ClearPending(pkg_.appId, scope);
        if (fs::IsDirectory(dir)) {
            if (fs::IsDirectoryEmpty(dir)) {
                ::RemoveDirectoryW(path::Long(dir).c_str());
            } else if (!out.deferredDeletes.empty()) {
                out.deferredDeletes.push_back(dir);  // removed afterwards if it is empty by then
            }
            // Anything else in the directory was not installed by us (logs, user data): keep it and say so.
            WIN32_FIND_DATAW fd{};
            UniqueFind f(::FindFirstFileExW(path::Long(path::Join(dir, L"*")).c_str(), FindExInfoBasic, &fd,
                                            FindExSearchNameMatch, nullptr, 0));
            if (f.valid()) {
                do {
                    if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..") && !EqualsIgnoreCase(fd.cFileName, kUninstallerName)) {
                        out.leftovers = true;
                    }
                } while (!out.leftovers && ::FindNextFileW(f.get(), &fd));
            }
        }
        ScheduleRebootOperations({}, pendingDelete_, dir, out);
        ::SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, path::Parent(dir).c_str(), nullptr);
        rep.Set(State::Completed, 1.0, {}, false);
        log::Info(L"Uninstall completed");
        return out;
    } catch (const Failure& f) {
        out.code = f.code();
        out.detail = Describe(f);
    } catch (const std::exception&) {
        out.code = ErrorCode::Internal;
        out.detail = L"Unexpected exception";
    }
    log::Error(L"Uninstall failed: %s [%s]", out.detail.c_str(), ErrorCodeName(out.code));
    if (journal) {
        rep.Set(State::RollingBack, -1, {}, false);
        const auto entries = journal->Entries();
        journal.reset();
        if (!JournalCommitted(entries)) {
            const auto stats = Rollback(entries, dir, scope, pkg_.appId);
            log::Info(L"Rollback: %u undone, %u failed", stats.undone, stats.failed);
            out.rolledBack = stats.failed == 0;
            if (stats.failed == 0) fs::DeleteTree(workDir);
            else RewriteJournal(path::Join(workDir, L"journal.jsonl"), stats.remaining);
        }
    } else {
        out.rolledBack = true;
    }
    if (pendingSet && out.rolledBack) ClearPending(pkg_.appId, scope);
    restart.Restart();
    rep.Set(State::Failed, -1, {}, false);
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Modify / verify

Outcome Engine::Modify(const InstallOptions& options, IProgressSink& sink, const std::atomic<bool>& cancel) {
    Outcome out;
    Reporter rep(sink);
    ComScope com;
    std::unique_ptr<Journal> journal;
    std::wstring dir, workDir;
    Scope scope = Scope::User;
    bool pendingSet = false;
    out.upgrade = true;  // a rollback restores the previous state

    try {
        rep.Set(State::Validating, -1);
        const auto product = FindInstalled(pkg_.appId);
        if (!product) throw Failure(ErrorCode::NotInstalled, L"No installation of " + pkg_.appId + L" was found");
        scope = product->scope;
        log::Info(L"Modify %s %s (%s scope)", pkg_.appId.c_str(), product->version.c_str(), ScopeName(scope));
        if (scope == Scope::Machine && !security::IsElevated()) {
            throw Failure(ErrorCode::ElevationRequired, L"Changing a per-machine installation requires administrator rights");
        }
        RecoverPending(scope);
        InstallRecord record = LoadVerifiedRecord(*product);
        dir = record.installDir;
        out.installDir = dir;
        if (fs::HasLinkInPath(dir)) throw Failure(ErrorCode::UnsafePath, L"Install directory goes through a link");

        // New choices: the recorded ones, changed by the options (defined ids only); required options stay on.
        std::map<std::string, bool> choices;
        for (const auto& opt : pkg_.ext.options) {
            const auto it = record.choices.find(opt.id);
            choices[opt.id] = opt.required || (it != record.choices.end() ? it->second : opt.defaultValue);
        }
        for (const auto& [id, on] : options.choices) {
            if (!choices.count(id)) throw Failure(ErrorCode::InvalidArguments, L"Unknown option " + Utf8ToWide(id));
            choices[id] = on;
        }
        std::set<std::string> turnedOn;
        for (const auto& opt : pkg_.ext.options) {
            const auto before = record.choices.find(opt.id);
            if (opt.required) choices[opt.id] = true;
            if (choices[opt.id] && (before == record.choices.end() || !before->second)) turnedOn.insert(opt.id);
        }
        const std::map<std::string, std::wstring> inputs = EffectiveInputs(options, &record);
        const std::wstring mainExe = record.mainExecutable.empty() ? std::wstring() : path::Join(dir, record.mainExecutable);
        const PlaceholderContext ctx{dir, mainExe, record.version, pkg_.appId, &inputs};
        const bool machineAdmin = scope == Scope::Machine && security::IsElevated();
        ThrowIfCancelled(cancel);

        rep.Set(State::Preparing, -1);
        SetPending(pkg_.appId, scope, dir);
        pendingSet = true;
        workDir = path::Join(dir, kWorkDirName);
        if (fs::Exists(workDir)) {
            if (fs::IsLinkLike(workDir)) throw Failure(ErrorCode::UnsafePath, L"Work directory is a link");
            fs::DeleteTree(workDir);
        }
        fs::CreateDirectories(workDir);
        ::SetFileAttributesW(path::Long(workDir).c_str(), FILE_ATTRIBUTE_HIDDEN);
        journal = std::make_unique<Journal>(path::Join(workDir, L"journal.jsonl"));
        journal->Begin(L"modify", dir, scope, pkg_.appId);
        const std::wstring backup = path::Join(workDir, L"b-" + RandomToken().substr(0, 10));
        fs::CreateDirectories(backup);

        rep.Set(State::Registering, -1, {}, false);
        // Shortcuts as chosen now; the others go.
        const auto wantShortcut = [&](Offer offer, bool chosen) { return offer == Offer::On || (OfferVisible(offer) && chosen); };
        const auto plans = PlanShortcuts(dir, scope, wantShortcut(pkg_.startMenuShortcut, options.startMenuShortcut),
                                         wantShortcut(pkg_.desktopShortcut, options.desktopShortcut), choices, ctx);
        std::vector<std::wstring> shortcuts;
        int linkIndex = 0;
        for (const auto& plan : plans) {
            std::wstring saved;
            if (fs::Exists(plan.link)) {
                saved = path::Join(backup, L"link" + std::to_wstring(linkIndex++) + L".lnk");
                journal->Shortcut(plan.link, saved);
                fs::Move(plan.link, saved);
            } else {
                journal->Shortcut(plan.link, L"");
            }
            if (!fs::IsDirectory(path::Parent(plan.link))) fs::CreateDirectories(path::Parent(plan.link));
            CreateShortcut(plan.link, plan.spec);
            shortcuts.push_back(plan.link);
        }
        for (const auto& old : record.shortcuts) {
            const bool kept = std::any_of(shortcuts.begin(), shortcuts.end(), [&](const std::wstring& d) { return EqualsIgnoreCase(d, old); });
            if (kept || !fs::Exists(old)) continue;
            const std::wstring saved = path::Join(backup, L"link" + std::to_wstring(linkIndex++) + L".lnk");
            journal->Backup(old, saved);
            fs::Move(old, saved);
        }
        // Registry and config files as chosen now.
        RegistryWriter writer(RootFor(scope), journal.get());
        const RegistrationContext rctx{&pkg_, dir, scope, &choices, ctx};
        const std::vector<RegistryItem> registry = ApplyRegistration(rctx, writer);
        std::vector<RegistryItem> obsolete;
        for (const auto& old : record.registry) {
            if (!StillWritten(old, registry)) obsolete.push_back(old);
        }
        RemoveRegistryItems(obsolete, writer);
        std::vector<RecordFile> files = record.files;
        WriteConfigFiles(true, dir, choices, ctx, journal.get(), backup, &files, out);
        for (const auto& opt : pkg_.ext.options) {
            if (opt.startupName.empty() || record.mainExecutable.empty()) continue;
            if (choices[opt.id]) {
                if (!WriteRunValue(opt.startupName, mainExe, opt.startupArgs)) out.warnings.push_back(L"Could not register " + opt.startupName);
            } else {
                DeleteRunValue(opt.startupName);
            }
        }

        // The rewritten install record (the old one is journaled) and its checksum in the uninstall key.
        const std::vector<EnvironmentItem> previousEnvironment = record.environment;
        const bool previousFirewall = record.firewall;
        record.files = files;
        record.choices = choices;
        record.inputs = Remembered(pkg_, inputs);
        record.shortcuts = shortcuts;
        record.registry = registry;
        record.environment = PlannedEnvironment(pkg_, choices, ctx);
        const std::vector<FirewallRule> firewall = machineAdmin ? PlannedFirewall(pkg_, dir, choices) : std::vector<FirewallRule>();
        record.firewall = machineAdmin ? !firewall.empty() : record.firewall;
        const std::string recordJson = json::Serialize(RecordToJson(record), 2);
        const std::wstring recordPath = path::Join(dir, kRecordName);
        const std::wstring savedRecord = path::Join(backup, kRecordName);
        journal->Backup(recordPath, savedRecord);
        if (!::CopyFileW(path::Long(recordPath).c_str(), path::Long(savedRecord).c_str(), TRUE)) ThrowWin32(L"Cannot back up the install record");
        fs::WriteAllAtomic(recordPath, {reinterpret_cast<const uint8_t*>(recordJson.data()), recordJson.size()});
        journal->Registry(SnapshotArp(pkg_.appId, scope));
        UpdateArpRecordHash(pkg_.appId, scope, Utf8ToWide(ToHex(Sha256::Of({reinterpret_cast<const uint8_t*>(recordJson.data()), recordJson.size()}))));
        // Steps of options that were just turned on (e.g. a driver component added later).
        RunActions(Action::When::AfterInstall, dir, choices, out, &turnedOn, &ctx);

        rep.Set(State::Finalizing, 0.99, {}, false);
        journal->Commit();
        ApplyEnvironment(rctx, previousEnvironment, out.warnings);
        if (machineAdmin && (!firewall.empty() || previousFirewall)) {
            std::wstring error;
            if (!ReplaceFirewallRules(L"FluentSetup:" + pkg_.appId, firewall, error)) out.warnings.push_back(error);
        }
        WriteConfigFiles(false, dir, choices, ctx, nullptr, {}, nullptr, out);
        NotifyAssociationsChanged();
        journal.reset();
        if (!fs::DeleteTree(workDir)) log::Warn(L"Could not fully remove %s", workDir.c_str());
        ClearPending(pkg_.appId, scope);
        rep.Set(State::Completed, 1.0, {}, false);
        log::Info(L"Modify completed");
        return out;
    } catch (const Failure& f) {
        out.code = f.code();
        out.detail = Describe(f);
    } catch (const std::exception&) {
        out.code = ErrorCode::Internal;
        out.detail = L"Unexpected exception";
    }
    log::Error(L"Modify failed: %s [%s]", out.detail.c_str(), ErrorCodeName(out.code));
    if (journal) {
        rep.Set(State::RollingBack, -1, {}, false);
        const auto entries = journal->Entries();
        journal.reset();
        if (!JournalCommitted(entries)) {
            const auto stats = Rollback(entries, dir, scope, pkg_.appId);
            log::Info(L"Rollback: %u undone, %u failed", stats.undone, stats.failed);
            out.rolledBack = stats.failed == 0;
            if (stats.failed == 0) fs::DeleteTree(workDir);
            else RewriteJournal(path::Join(workDir, L"journal.jsonl"), stats.remaining);
        }
    } else {
        out.rolledBack = true;
    }
    if (pendingSet && out.rolledBack) ClearPending(pkg_.appId, scope);
    rep.Set(State::Failed, -1, {}, false);
    return out;
}

std::vector<std::wstring> Engine::VerifyFiles() const {
    std::vector<std::wstring> damaged;
    const auto product = FindInstalled(pkg_.appId);
    if (!product) return damaged;
    InstallRecord record;
    try {
        record = LoadVerifiedRecord(*product);
    } catch (const Failure&) {
        damaged.emplace_back(kRecordName);
        return damaged;
    }
    std::vector<uint8_t> buffer(1u << 20);
    for (const auto& f : record.files) {
        if (f.preserve) continue;  // user data may change
        const std::wstring p = path::Join(record.installDir, f.path);
        UniqueHandle h(::CreateFileW(path::Long(p).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                     FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        LARGE_INTEGER size{};
        if (!h || !::GetFileSizeEx(h.get(), &size) || static_cast<uint64_t>(size.QuadPart) != f.size) {
            damaged.push_back(f.path);
            continue;
        }
        Sha256 hash;
        DWORD got = 0;
        while (::ReadFile(h.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) && got > 0) hash.Update(buffer.data(), got);
        if (hash.Finish() != f.sha256) damaged.push_back(f.path);
    }
    if (!fs::Exists(path::Join(record.installDir, kUninstallerName))) damaged.emplace_back(kUninstallerName);
    return damaged;
}

}  // namespace fsetup::install
