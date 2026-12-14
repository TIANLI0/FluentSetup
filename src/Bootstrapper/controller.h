// The non-elevated install controller. Owns one installer session: computes defaults, validates what a front end asks
// for, runs the engine (in this process, or in the elevated worker for per-machine work) and fans progress out to the
// current front end. Front ends can be swapped mid-session (WinUI -> Win32 fallback) without re-running anything.
#pragma once

#include "Archive/container.h"
#include "Bootstrapper/args.h"
#include "Bootstrapper/localization.h"
#include "Common/json.h"
#include "IPC/pipe.h"
#include "Install.Core/engine.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace fsetup::boot {

// Install: Setup.exe. Uninstall: /uninstall (or uninstall.exe). Modify: /modify or /repair on an installed app.
enum class Mode { Install, Uninstall, Modify };
// What the current (or last) operation of the session is: the mode's own operation, or a repair in modify mode.
enum class Operation { Install, Uninstall, Modify, Repair };

class IListener {
public:
    virtual ~IListener() = default;
    virtual void OnProgress(const install::Progress& p) = 0;
    virtual void OnDone(const install::Outcome& o) = 0;
    // Modify mode: the answer to CheckForUpdate, as the UI message {t: "updateCheck", ok, available, version, notesUrl}.
    // Called on a background thread.
    virtual void OnUpdateCheck(const json::Value& /*message*/) {}
};

class Controller {
public:
    Controller(const install::Package& pkg, const archive::Container& container, Mode mode, Strings& strings,
               const Args& args, std::wstring logPath);
    ~Controller();
    Controller(const Controller&) = delete;
    Controller& operator=(const Controller&) = delete;

    [[nodiscard]] Mode mode() const noexcept { return mode_; }
    [[nodiscard]] const install::Package& package() const noexcept { return pkg_; }
    [[nodiscard]] const archive::Container& container() const noexcept { return container_; }
    [[nodiscard]] const Strings& strings() const noexcept { return strings_; }
    [[nodiscard]] const std::wstring& logPath() const noexcept { return logPath_; }
    [[nodiscard]] const install::Existing& existing() const noexcept { return existing_; }

    // The "hello" document shared by both front ends (see shared/protocols/ui-protocol.md). bannerPath: the extracted
    // ui.banner file (WinUI); the Win32 front end reads the banner with ReadFrontendFile instead.
    [[nodiscard]] json::Value Hello(const std::wstring& iconPath, const std::wstring& bannerPath = {}) const;
    // Whether the first page offers the language picker: an install of a package whose ui.languages names more than
    // one language, unless ui.languagePicker is false.
    [[nodiscard]] bool LanguagePicker() const;
    // The picker's choice: switches the UI language of this session (hello, messages, worker log, the language recorded
    // for uninstall.exe). Only before the operation starts and only to an offered language; false otherwise. The front
    // end then asks for a fresh Hello().
    bool SetLanguage(const std::wstring& tag);
    // Reply to a "checkPath" request: {t:"pathCheck", path, normalized, ok, message, requiredBytes, freeBytes}.
    [[nodiscard]] json::Value CheckPath(const std::wstring& dir, install::Scope scope) const;
    // Reply to a "checkInput" request: {t:"inputCheck", id, value, ok, message} (message localized, empty when ok).
    [[nodiscard]] json::Value CheckInput(const std::string& id, const std::wstring& value) const;
    [[nodiscard]] install::InstallOptions DefaultOptions() const;
    // variantSelection "auto": the first variant other than the default whose requirements limited to it are all
    // installed already, else the default (the fallback, typically the self-contained build).
    [[nodiscard]] std::string AutoVariant() const;
    // Whether every requirement limited to this variant is installed already (variantSelection "auto" offers only those).
    [[nodiscard]] bool VariantRunnable(const std::string& id) const;
    // The web links the front ends show (app.website, app.links, app.releaseNotesUrl, app.supportUrl, in that order,
    // each address once), with the label in the UI language. Front ends refer to them by index ("openLink").
    struct Link {
        std::wstring label, url;
        // What the front ends draw next to the label: "website", "github", "releaseNotes", "support" or "link".
        std::string icon;
    };
    [[nodiscard]] std::vector<Link> Links() const;
    // Opens link `index` of Links() in the user's browser, never with this process's (possibly elevated) token.
    // Returns at once; false for an unknown index.
    bool OpenLink(size_t index) const;
    // Validates options coming from a front end against the package's offers. Returns false if they are not allowed.
    bool SanitizeOptions(const json::Value& v, install::InstallOptions& out) const;
    // English description of the first input problem (an id the package does not define, a missing required value, a
    // value that does not match); empty if every input value is acceptable.
    [[nodiscard]] std::wstring InputProblem(const install::InstallOptions& o) const;
    // Decodes one file of the package's frontend set into memory and verifies its SHA-256 (e.g. the banner).
    bool ReadFrontendFile(const std::wstring& relativePath, std::vector<uint8_t>& out, uint64_t maxBytes) const;

    // Starts the operation asynchronously. Ignored if one is running. `owner` parents the UAC prompt.
    void Start(const install::InstallOptions& options, HWND owner);
    // Modify mode: verifies the installed files and, if any is missing or damaged, runs the same version's Setup.exe
    // (recorded original or update source) with /passive (/quiet in quiet mode). Asynchronous like Start.
    void Repair(HWND owner);
    // Modify mode with an update source: looks on a background thread for a newer published version (nothing is
    // downloaded) and reports it to the listener (OnUpdateCheck). Once per session; later calls repeat the answer.
    void CheckForUpdate();
    // Modify mode: starts this installation's uninstall.exe /install-update /passive (download, verification and the
    // new Setup.exe are the updater's), after which the session should end. False if it could not be started.
    bool StartUpdate() const;
    // The per-app single-instance lock: a repair releases it for the Setup.exe it runs and takes it back afterwards.
    void SetInstanceLock(std::function<void()> release, std::function<bool()> reacquire) {
        releaseLock_ = std::move(release);
        reacquireLock_ = std::move(reacquire);
    }
    void Cancel();
    [[nodiscard]] bool Started() const;
    [[nodiscard]] bool Running() const;
    bool WaitDone(DWORD ms) const;
    [[nodiscard]] std::optional<install::Outcome> Result() const;
    [[nodiscard]] Operation operation() const;

    // Atomically returns the latest state and installs `listener` (nullptr to detach).
    void Attach(IListener* listener, install::Progress* last, std::optional<install::Outcome>* outcome, bool* started);

    [[nodiscard]] json::Value DoneMessage(const install::Outcome& o) const;
    [[nodiscard]] bool CanLaunch() const;
    void LaunchApp(const std::vector<std::wstring>& args = {}) const;
    // After a quiet install started by an app's own updater (/relaunch): start the app again with install.relaunchArgs.
    void Relaunch() const { LaunchApp(pkg_.ext.relaunchArgs); }
    void MarkClosedByUser() { closedByUser_ = true; }
    // The outcome's ErrorCode, 3010 (ERROR_SUCCESS_REBOOT_REQUIRED) for a success that needs a restart.
    [[nodiscard]] int ExitCode() const;

    // Deletes files the engine could not remove while the original uninstaller was running (per-user uninstall).
    void CompleteDeferred(HANDLE originProcess) const;

private:
    enum class RepairResult { None, NoProblems, Repaired, NoSource };
    bool Begin(Operation op);
    void Run(install::InstallOptions options, HWND owner);
    void RunRepair();
    [[nodiscard]] std::optional<install::InstallRecord> PreviousRecord() const;
    install::Outcome RunElevated(const install::InstallOptions& options, HWND owner, const char* op = nullptr);
    void Publish(const install::Progress& p);
    void Finish(install::Outcome o);

    const install::Package& pkg_;
    const archive::Container& container_;
    Mode mode_;
    Strings& strings_;
    const Args& args_;
    std::wstring logPath_;
    install::Existing existing_;
    std::function<void()> releaseLock_;
    std::function<bool()> reacquireLock_;
    mutable std::once_flag signerOnce_;
    mutable archive::SignerInfo signer_;

    mutable std::mutex mutex_;          // session state
    std::recursive_mutex listenerMutex_; // listener installation + delivery
    IListener* listener_ = nullptr;
    install::Progress last_;
    std::optional<install::Outcome> outcome_;
    bool started_ = false;
    bool running_ = false;
    bool closedByUser_ = false;
    Operation operation_ = Operation::Install;
    RepairResult repair_ = RepairResult::None;
    std::atomic<bool> cancel_{false};
    ipc::Channel* workerChannel_ = nullptr;
    std::thread thread_;
    UniqueHandle doneEvent_;
    // Shared with the update-check thread, which is detached (a slow network must not hold up closing the window).
    struct UpdateShared {
        std::mutex m;
        IListener* listener = nullptr;
        bool started = false;
        std::optional<json::Value> answer;
    };
    std::shared_ptr<UpdateShared> update_ = std::make_shared<UpdateShared>();
};

// Classification used by both front ends and the exit code.
bool IsRetryable(ErrorCode code) noexcept;

}  // namespace fsetup::boot
