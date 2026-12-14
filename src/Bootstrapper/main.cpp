// FluentSetup bootstrapper: the entry point of every generated Setup.exe and of the installed uninstall.exe.
// Native Win32 + C++20 only; no .NET, no Windows App Runtime, no WebView2. The network is used only for prerequisite
// downloads and for /check-update and /install-update.
#include "Archive/container.h"
#include "Bootstrapper/args.h"
#include "Bootstrapper/controller.h"
#include "Bootstrapper/localization.h"
#include "Bootstrapper/updater.h"
#include "Bootstrapper/winui_host.h"
#include "Common/fs.h"
#include "Common/log.h"
#include "Common/path.h"
#include "Common/security.h"
#include "Common/text.h"
#include "Install.Core/installed.h"
#include "Install.Core/package.h"
#include "Install.Worker/worker.h"
#include "Setup.Win32/fallback_ui.h"

#include <commctrl.h>
#include <sddl.h>
#include <shellapi.h>

#include <future>
#include <memory>
#include <mutex>
#include <thread>

using namespace fsetup;

namespace {

constexpr wchar_t kProductVersion[] = L"1.6.1";

DWORD OsBuild() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const auto fn = reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    OSVERSIONINFOW info{sizeof(info)};
    return fn && fn(&info) == 0 ? info.dwBuildNumber : 0;
}

std::wstring Timestamp() {
    SYSTEMTIME t{};
    ::GetLocalTime(&t);
    return Printf(L"%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
}

void ShowError(const std::wstring& title, const std::wstring& instruction, const std::wstring& content) {
    TASKDIALOGCONFIG tdc{sizeof(tdc)};
    tdc.dwFlags = TDF_SIZE_TO_CONTENT;
    tdc.pszWindowTitle = title.c_str();
    tdc.pszMainIcon = TD_ERROR_ICON;
    tdc.pszMainInstruction = instruction.c_str();
    tdc.pszContent = content.c_str();
    tdc.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    if (FAILED(::TaskDialogIndirect(&tdc, nullptr, nullptr, nullptr))) {
        ::MessageBoxW(nullptr, (instruction + L"\n\n" + content).c_str(), title.c_str(), MB_ICONERROR | MB_OK);
    }
}

// One setup/uninstall per app at a time, across users and sessions: the named mutex Global\FluentSetup-<appId>. It is
// owned by a helper thread so that any thread can give it up (a repair hands over to another Setup.exe, which takes
// the same lock).
class InstanceLock {
public:
    InstanceLock() = default;
    InstanceLock(const InstanceLock&) = delete;
    InstanceLock& operator=(const InstanceLock&) = delete;
    ~InstanceLock() { Release(); }

    // False if another setup holds the lock, or if the mutex cannot be created or opened (`error` = the Win32 error):
    // a mutex we may not wait on is treated as held, never as absent.
    bool Acquire(const std::wstring& name, DWORD& error) {
        // Every signed-in user (and services) may wait on it and release what they own, so setups in other sessions
        // see each other; only SYSTEM and administrators may do more. OW limits the creator's implicit owner rights,
        // so whoever creates it first cannot lock others out by rewriting its security.
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;0x001F0001;;;SY)(A;;0x001F0001;;;BA)(A;;0x00100001;;;AU)(A;;0x00100001;;;IU)(A;;0x00100001;;;OW)",
                SDDL_REVISION_1, &sd, nullptr)) {
            error = ::GetLastError();
            return false;
        }
        SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
        mutex_.reset(::CreateMutexExW(&sa, name.c_str(), 0, SYNCHRONIZE | MUTEX_MODIFY_STATE));
        error = mutex_ ? 0 : ::GetLastError();
        ::LocalFree(sd);
        if (!mutex_) return false;
        release_.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!release_) {
            error = ::GetLastError();
            return false;
        }
        std::promise<bool> owned;
        std::future<bool> result = owned.get_future();
        thread_ = std::thread([this, owned = std::move(owned)]() mutable {
            const DWORD wait = ::WaitForSingleObject(mutex_.get(), 0);
            const bool mine = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;  // abandoned: the previous owner died
            owned.set_value(mine);
            if (!mine) return;
            ::WaitForSingleObject(release_.get(), INFINITE);
            ::ReleaseMutex(mutex_.get());
        });
        const bool mine = result.get();
        if (!mine) {
            thread_.join();
            error = ERROR_ALREADY_EXISTS;
        }
        return mine;
    }

    // Any thread; idempotent. Acquire may be called again afterwards.
    void Release() {
        std::lock_guard lock(releaseMutex_);
        if (release_) ::SetEvent(release_.get());
        if (thread_.joinable()) thread_.join();
    }

private:
    UniqueHandle mutex_, release_;
    std::thread thread_;
    std::mutex releaseMutex_;
};

// The installed uninstall.exe cannot delete itself while running. Phase 1 copies it to a private temp directory,
// runs the copy (phase 2) and waits for its result, so callers (Settings, scripts) still get the real exit code.
int RunUninstallPhase1(const std::wstring& self) {
    // A running copy cannot remove itself, so each uninstall sweeps the copies earlier ones left behind (one still in
    // use simply fails to delete). Links are skipped; the directories were created private to this user.
    WIN32_FIND_DATAW fd{};
    const std::wstring tempRoot = path::TempRoot();
    UniqueFind find(::FindFirstFileExW(path::Join(tempRoot, L"FluentSetup-u-*").c_str(), FindExInfoBasic, &fd,
                                       FindExSearchLimitToDirectories, nullptr, 0));
    for (bool more = find.valid(); more; more = ::FindNextFileW(find.get(), &fd)) {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const std::wstring stale = path::Join(tempRoot, fd.cFileName);
        if (::DeleteFileW(path::Join(stale, L"uninstall.exe").c_str()) || ::GetLastError() == ERROR_FILE_NOT_FOUND) {
            ::RemoveDirectoryW(stale.c_str());
        }
    }
    const std::wstring tempDir = path::Join(path::TempRoot(), L"FluentSetup-u-" + RandomToken().substr(0, 16));
    if (security::CreatePrivateDirectory(tempDir) != 0) return static_cast<int>(ErrorCode::IoError);
    const std::wstring copy = path::Join(tempDir, L"uninstall.exe");
    if (!::CopyFileW(self.c_str(), copy.c_str(), TRUE)) return static_cast<int>(ErrorCode::IoError);

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE readEnd = nullptr, writeEnd = nullptr;
    if (!::CreatePipe(&readEnd, &writeEnd, &sa, 0)) return static_cast<int>(ErrorCode::Internal);
    UniqueHandle reader(readEnd), writer(writeEnd);
    ::SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
    HANDLE selfHandle = nullptr;
    ::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentProcess(), ::GetCurrentProcess(), &selfHandle, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                      TRUE, 0);  // query: phase 2 passes our PID (GetProcessId) to the elevated worker as --wait-pid
    UniqueHandle selfDup(selfHandle);

    // Forward the public switches the user gave us, then add the phase-2 handshake.
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    std::wstring cmd = boot::QuoteArg(copy);
    for (int i = 1; argv && i < argc; ++i) cmd += L" " + boot::QuoteArg(argv[i]);
    if (argv) ::LocalFree(argv);
    cmd += L" --phase2 --origin-dir " + boot::QuoteArg(path::Parent(self)) + L" --origin-process " +
           std::to_wstring(reinterpret_cast<uintptr_t>(selfHandle)) + L" --result-pipe " +
           std::to_wstring(reinterpret_cast<uintptr_t>(writeEnd));

    SIZE_T attrSize = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    auto attrBuffer = std::make_unique<uint8_t[]>(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuffer.get());
    ::InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize);
    HANDLE inherit[] = {writeEnd, selfHandle};
    ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    const BOOL ok = ::CreateProcessW(copy.c_str(), cmd.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT, nullptr,
                                     tempDir.c_str(), &si.StartupInfo, &pi);
    ::DeleteProcThreadAttributeList(attrs);
    if (!ok) return static_cast<int>(ErrorCode::Internal);
    UniqueHandle process(pi.hProcess), thread(pi.hThread);
    writer.reset();  // only the child holds the write end now

    int code = 0;
    DWORD read = 0;
    if (::ReadFile(reader.get(), &code, sizeof(code), &read, nullptr) && read == sizeof(code)) return code;
    ::WaitForSingleObject(process.get(), INFINITE);
    DWORD exitCode = static_cast<DWORD>(ErrorCode::Internal);
    ::GetExitCodeProcess(process.get(), &exitCode);
    return static_cast<int>(exitCode);
}

// The worker's log: a duplicate of the parent's open log handle (--log-handle). The handle was opened by the unelevated
// parent with its own rights, so writing through it gives that process nothing it did not have.
bool AdoptParentLog(unsigned long parentPid, unsigned long long handleValue, const std::wstring& logPath) {
    UniqueHandle parent(::OpenProcess(PROCESS_DUP_HANDLE, FALSE, parentPid));
    HANDLE copy = nullptr;
    if (!parent || !::DuplicateHandle(parent.get(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handleValue)), ::GetCurrentProcess(),
                                      &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        return false;
    }
    return log::Adopt(copy, logPath, L"worker");
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // Hardening before anything else: system32-only DLL search (Setup.exe usually runs from Downloads), terminate on
    // heap corruption.
    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    ::HeapSetInformation(nullptr, HeapEnableTerminationOnCorruption, nullptr, 0);
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);

    boot::Args args;
    std::wstring argError;
    const bool argsOk = boot::ParseArgs(::GetCommandLineW(), args, argError);
    // The elevated worker runs hidden and nobody can answer a message box there: it must never show one.
    const bool quiet = argsOk ? args.quiet || args.worker
                              : (wcsstr(::GetCommandLineW(), L"/quiet") || wcsstr(::GetCommandLineW(), L"/silent") ||
                                 wcsstr(::GetCommandLineW(), L"--worker"));
    const std::wstring self = path::ModulePath();

    // ---- open and validate our own package --------------------------------------------------------------------
    std::unique_ptr<archive::Container> container;
    install::Package pkg;
    std::wstring packageError;
    archive::SignatureState signature = archive::SignatureState::Unsigned;
    long signatureStatus = 0;
    try {
        container = archive::Container::Open(self);
        signature = archive::CheckSignature(self, &signatureStatus);
        if (signature == archive::SignatureState::Tampered) {
            throw Failure(ErrorCode::PackageCorrupt, Printf(L"The digital signature does not match the file (0x%08lX)", signatureStatus));
        }
        if (signature == archive::SignatureState::Distrusted) {
            throw Failure(ErrorCode::PackageCorrupt, Printf(L"The publisher's certificate has been revoked or is explicitly distrusted (0x%08lX)", signatureStatus));
        }
        pkg = install::ParsePackage(container->HeaderJson(),
                                    [&](uint64_t offset, uint64_t size) { return container->StreamRangeValid(offset, size); });
    } catch (const Failure& f) {
        packageError = f.detail();
    }

    // The language of the install: uninstall.exe and /modify open in the language the user installed in. An explicit
    // /lang still wins. Setup.exe itself (install, update) starts from the Windows language as usual.
    std::wstring language = argsOk ? args.language : std::wstring();
    if (language.empty() && argsOk && !args.worker && !pkg.appId.empty() &&
        (args.uninstall || args.modify || args.repair || pkg.IsUninstaller())) {
        if (const auto installed = install::FindInstalled(pkg.appId)) language = installed->language;
    }
    std::vector<std::wstring> offered;
    for (const auto& l : pkg.ui["languages"].array()) offered.push_back(l.asWide());
    boot::Strings strings;
    strings.Load(language, pkg.ui["defaultLanguage"].asWide(), pkg.ui["strings"], offered);
    const std::wstring appName = pkg.name.empty() ? path::FileName(self) : pkg.name;
    const bool updateMode = argsOk && (args.checkUpdate || args.installUpdate);
    const bool modifyMode = argsOk && !updateMode && (args.modify || args.repair);
    const bool uninstallMode = argsOk && !updateMode && !modifyMode && (args.uninstall || pkg.IsUninstaller());

    std::wstring logPath = argsOk ? args.logPath : std::wstring();
    // The elevated worker writes to its parent's log through a copy of the parent's own handle: it never opens a path
    // an unelevated process chose. Without that handle, only a path below its own %TEMP%\FluentSetup.
    bool logOpen = false;
    std::wstring refusedLog;
    if (argsOk && args.worker) {
        if (args.logHandle) logOpen = AdoptParentLog(args.parentPid, args.logHandle, logPath);
        if (!logOpen && !logPath.empty() && !boot::IsWorkerLogPath(logPath, path::TempRoot())) {
            refusedLog = logPath;
            logPath.clear();
        }
    }
    if (logPath.empty()) {
        const std::wstring id = pkg.appId.empty() ? L"package" : pkg.appId;
        logPath = path::Join(path::Join(path::TempRoot(), L"FluentSetup"),
                             id + (updateMode ? L"-update-" : uninstallMode ? L"-uninstall-" : modifyMode ? L"-modify-" : L"-install-") +
                                 Timestamp() + L".log");
    }
    if (!logOpen) log::Open(logPath, args.worker ? L"worker" : args.phase2 ? (modifyMode ? L"modify" : L"uninstall") : updateMode ? L"update" : L"setup");
    if (!refusedLog.empty()) log::Warn(L"Not writing to %s: the elevated worker logs only below its own temporary folder", refusedLog.c_str());
    log::Info(L"FluentSetup %s (%s) started: %s", kProductVersion,
#if defined(_M_ARM64)
              L"arm64",
#else
              L"x64",
#endif
              ::GetCommandLineW());
    log::Info(L"UI language %s (user UI language 0x%04X)", strings.Language().c_str(), ::GetUserDefaultUILanguage());
    log::Info(L"Windows build %lu, elevated=%d%s, signature=%d (0x%08lX)", OsBuild(), security::IsElevated() ? 1 : 0,
              security::HasLinkedToken() ? L"" : L" (no UAC split token)", static_cast<int>(signature), signatureStatus);

    if (!packageError.empty()) {
        log::Error(L"Package validation failed: %s", packageError.c_str());
        if (!quiet) ShowError(appName, strings.Get("error.PackageCorrupt"), packageError);
        return static_cast<int>(ErrorCode::PackageCorrupt);
    }
    if (!argsOk) {
        log::Error(L"Invalid command line: %s", argError.c_str());
        if (!quiet) ShowError(appName, strings.Get("error.InvalidArguments"), argError + L"\n\n" + strings.Get("usage"));
        return static_cast<int>(ErrorCode::InvalidArguments);
    }
    if (args.help) {
        if (!quiet) ::MessageBoxW(nullptr, strings.Get("usage").c_str(), appName.c_str(), MB_ICONINFORMATION | MB_OK);
        return 0;
    }
    log::Info(L"Package %s %s (%s), %zu files, %s", pkg.appId.c_str(), pkg.version.c_str(), pkg.kind.c_str(),
              pkg.payload.files.size(), FormatBytes(pkg.payload.totalRaw).c_str());
    if (!args.uiSimulate.empty() && !pkg.testHooks) {
        // Test hook for the WinUI fallback tests: only packages built with "fsetup build --test-hooks" honour it.
        log::Warn(L"--ui-simulate is ignored: the package was not built with test hooks");
        args.uiSimulate.clear();
    }

    if (args.worker) {
        const int code = worker::RunWorker(args, pkg, *container);
        log::Info(L"Worker exit code %d", code);
        return code;
    }
    if (pkg.minWindowsBuild && OsBuild() < pkg.minWindowsBuild) {
        log::Error(L"Windows build %lu is older than the required %u", OsBuild(), pkg.minWindowsBuild);
        if (!quiet) ShowError(appName, strings.Get("error.UnsupportedSystem"), Printf(L"Windows build %lu < %u", OsBuild(), pkg.minWindowsBuild));
        return static_cast<int>(ErrorCode::UnsupportedSystem);
    }
    if (updateMode) {
        // Looks for a newer Setup.exe of this app and runs it (it takes the per-app mutex itself).
        const int code = boot::RunUpdate(pkg, args, strings);
        log::Info(L"Exit code %d", code);
        log::Close();
        return code;
    }
    // The uninstaller relocates itself for /modify and /repair too: a repair reinstalls the same version, which
    // replaces uninstall.exe. Phase 1 only waits for the copy's exit code and gives up its handle on the file, so the
    // reinstall can move the running uninstall.exe aside (renaming a running program is allowed, writing it is not).
    if ((uninstallMode || modifyMode) && pkg.IsUninstaller() && !args.phase2) {
        log::Info(L"Relocating the uninstaller to a temporary directory");
        log::Close();
        if (modifyMode) container.reset();
        return RunUninstallPhase1(self);
    }

    // One setup/uninstall per app at a time (across users and sessions).
    InstanceLock instance;
    const std::wstring lockName = L"Global\\FluentSetup-" + pkg.appId;
    if (DWORD lockError = 0; !instance.Acquire(lockName, lockError)) {
        if (lockError == ERROR_ALREADY_EXISTS) log::Error(L"Another setup of %s is running", pkg.appId.c_str());
        else log::Error(L"The single-instance lock of %s cannot be opened (%s); assuming another setup is running", pkg.appId.c_str(), Win32Message(lockError).c_str());
        if (!quiet) ShowError(appName, strings.Fmt("error.AlreadyRunning", {appName}), {});
        return static_cast<int>(ErrorCode::AlreadyRunning);
    }

    const boot::Mode mode = uninstallMode ? boot::Mode::Uninstall : modifyMode ? boot::Mode::Modify : boot::Mode::Install;
    boot::Controller controller(pkg, *container, mode, strings, args, logPath);
    controller.SetInstanceLock([&instance] { instance.Release(); },
                               [&instance, &lockName] {
                                   DWORD error = 0;
                                   return instance.Acquire(lockName, error);
                               });
    const auto& existing = controller.existing();
    if ((mode == boot::Mode::Uninstall && !existing.product) || (mode == boot::Mode::Modify && (!existing.product || existing.foreign))) {
        log::Error(L"%s is not installed%s", pkg.appId.c_str(), existing.product ? L" by FluentSetup (no install record)" : L"");
        if (!quiet) ShowError(appName, strings.Get("error.NotInstalled"), {});
        return static_cast<int>(ErrorCode::NotInstalled);
    }
    std::wstring refused;
    if (mode == boot::Mode::Modify && !pkg.IsUninstaller() && existing.relation != install::Relation::Same) {
        // Changing or repairing needs the package of the installed version (uninstall.exe always is).
        refused = Printf(L"/modify and /repair need the setup of the installed version %s (this is %s); use the installed uninstall.exe",
                         existing.product->version.c_str(), pkg.version.c_str());
    }
    if (mode != boot::Mode::Uninstall) {
        for (const auto& [id, value] : args.inputs) {
            if (!pkg.ext.FindInput(id)) refused = L"Unknown input: /input " + Utf8ToWide(id);
        }
    }
    if (!refused.empty()) {
        log::Error(L"Invalid command line: %s", refused.c_str());
        if (!quiet) ShowError(appName, strings.Get("error.InvalidArguments"), refused);
        return static_cast<int>(ErrorCode::InvalidArguments);
    }

    int exitCode = 0;
    if (quiet) {
        const install::InstallOptions options = controller.DefaultOptions();
        const bool machine = mode == boot::Mode::Install ? options.scope == install::Scope::Machine
                                                         : controller.existing().product->scope == install::Scope::Machine;
        // A per-machine operation started without administrator rights (typically an app's own updater updating a
        // per-machine install) asks for them with the UAC prompt, as Inno Setup and NSIS do. Deployment tools run
        // elevated and never see it; a declined prompt ends with ElevationRequired.
        if (machine && !security::IsElevated() && !args.repair) log::Info(L"Quiet per-machine operation: requesting administrator rights");
        if (args.repair) controller.Repair(nullptr);
        else controller.Start(options, nullptr);
        controller.WaitDone(INFINITE);
        exitCode = controller.ExitCode();
        // An app's own updater ran us silently and exited; start it again (Inno /RELAUNCH=1, NSIS-style /UPDATE). Not
        // after 3010: files of the app are still waiting for the restart.
        if (exitCode == 0 && args.relaunch && mode == boot::Mode::Install) controller.Relaunch();
    } else {
        bool finished = false, resume = false;
        if (args.ui != boot::UiChoice::Win32) {
            const boot::WinUiResult r = boot::RunWinUi(controller, args.uiSimulate);
            if (r.outcome == boot::WinUiOutcome::Finished) {
                finished = true;
                log::Info(L"Front end: WinUI");
            } else {
                resume = r.outcome == boot::WinUiOutcome::FallbackResume;
                log::Warn(L"Front end: falling back to Win32 (%s): %s", resume ? L"resuming session" : L"fresh", r.reason.c_str());
            }
        } else {
            log::Info(L"Front end: Win32 (requested)");
        }
        if (!finished) win32ui::Run(controller, resume);
        if (controller.Running()) controller.WaitDone(INFINITE);
        exitCode = controller.ExitCode();
        // Passive mode (Inno /SILENT) from an app's updater: the window closed itself; start the app again.
        if (args.passive && exitCode == 0 && args.relaunch && mode == boot::Mode::Install) controller.Relaunch();
    }

    if (args.phase2) {
        HANDLE resultPipe = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(args.resultPipe));
        DWORD written = 0;
        ::WriteFile(resultPipe, &exitCode, sizeof(exitCode), &written, nullptr);
        ::CloseHandle(resultPipe);
        controller.CompleteDeferred(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(args.originProcess)));
    }
    log::Info(L"Exit code %d", exitCode);
    log::Close();
    return exitCode;
}
